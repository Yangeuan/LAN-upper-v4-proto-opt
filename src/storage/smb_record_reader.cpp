#include "smb_record_reader.h"
#include "http_range_record_client.h"

#include "dataparser.h"
#include "frame_def.h"
#include "scope_simd.h"
#include "scope_thread_pools.h"
#include "tdms_writer.h"
#include "voltageconverter.h"
#include "waveformmodel.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QRunnable>
#include <QSaveFile>
#include <QSemaphore>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTextStream>
#include <QThreadPool>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <list>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <lm.h>
#endif

namespace {
constexpr int kSegmentHeaderBytes = 64;
constexpr quint16 kSegmentHeaderVersion = 2;
constexpr int kOverviewHeaderBytes = 44;
constexpr quint16 kOverviewVersion = 1;
constexpr int kRecordEndBytes = 24;
constexpr quint32 kMaxBlockPoints = 1048576;
constexpr qint64 kMaxSegmentBytes = 1024LL * 1024LL * 1024LL;
constexpr quint64 kDownloadChunkBytes = 4ULL * 1024ULL * 1024ULL;
constexpr quint64 kMaxOvwDiskCacheBytes = 384ULL * 1024ULL * 1024ULL;
constexpr quint64 kTargetOvwDiskCacheBytes = 320ULL * 1024ULL * 1024ULL;
constexpr quint32 kOvwL2Ratio = 8u;

struct SegmentHeader {
    quint64 recordId;
    quint32 index;
    quint32 channelMask;
    quint64 firstPoint;
    quint32 sampleRate;
    quint32 pointCount;
    quint16 version = kSegmentHeaderVersion;
    quint16 headerLen = kSegmentHeaderBytes;
    quint32 flags = 0;
    quint32 syncUncertaintyNs = 0;
    qint64 firstPointEpochNs = -1;
    qint64 lastPointEpochNs = -1;
};

struct SegmentOverview {
    quint64 firstPoint = 0;
    quint32 pointCount = 0;
    quint32 bucketPoints = SmbOverviewBucketPoints;
    quint32 bucketCount = 0;
    quint32 bucketCountL2 = 0;
    quint32 channelMask = 0;
    bool isProbe = false;
    QVector<QVector<qint16>> channels;   // 每个激活通道存放 bucketCount * 2 个 [min, max]
    QVector<QVector<qint16>> channelsL2; // 8:1 L2 金字塔（2048 点/桶），加速大跨度缩略图折叠
};

struct SegmentBlockEntry {
    quint32 firstPt = 0;
    quint32 count = 0;
    qint64 dataOffset = 0;
};

struct SegmentBlockIndex {
    SegmentHeader header{};
    qint64 fileSize = 0;
    QVector<SegmentBlockEntry> blocks;
    bool complete = false;
};

struct CachedRawBlock {
    quint64 key = 0; // (quint64(segIndex) << 32) | blockIdx
    quint32 count = 0;
    quint32 channelMask = 0;
    QByteArray data;
};

void buildOverviewL2(SegmentOverview &ovw)
{
    if (!ovw.bucketCount || !ovw.channelMask) {
        ovw.bucketCountL2 = 0;
        ovw.channelsL2.clear();
        return;
    }
    const quint32 l2Count = (ovw.bucketCount + kOvwL2Ratio - 1u) / kOvwL2Ratio;
    ovw.bucketCountL2 = l2Count;
    ovw.channelsL2.resize(WD6522_CHANNEL_COUNT);
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (!(ovw.channelMask & (1u << ch))) continue;
        const auto &src = ovw.channels.at(ch);
        if (src.size() < int(ovw.bucketCount * 2u)) continue;
        QVector<qint16> l2(int(l2Count * 2u));
        const qint16 *sPtr = src.constData();
        qint16 *dPtr = l2.data();
        for (quint32 b2 = 0; b2 < l2Count; ++b2) {
            const quint32 bStart = b2 * kOvwL2Ratio;
            const quint32 bEnd = qMin(ovw.bucketCount, bStart + kOvwL2Ratio);
            qint16 mn = sPtr[bStart * 2u];
            qint16 mx = sPtr[bStart * 2u + 1u];
            for (quint32 b = bStart + 1u; b < bEnd; ++b) {
                const qint16 lo = sPtr[b * 2u];
                const qint16 hi = sPtr[b * 2u + 1u];
                if (lo < mn) mn = lo;
                if (hi > mx) mx = hi;
            }
            dPtr[b2 * 2u] = mn;
            dPtr[b2 * 2u + 1u] = mx;
        }
        ovw.channelsL2[ch] = std::move(l2);
    }
}
} // namespace

struct SmbOverviewCache {
    static constexpr int kMaxOverviewEntries = 256;
    static constexpr quint64 kMaxRawBlockCacheBytes = 48ULL * 1024ULL * 1024ULL;

    QMutex mutex;
    QHash<quint32, std::shared_ptr<const SegmentOverview>> segments;
    std::list<quint32> segLru;
    QHash<quint32, std::list<quint32>::iterator> segLruPos;

    QHash<quint32, std::shared_ptr<const SegmentBlockIndex>> blockIndices;

    QHash<quint64, std::shared_ptr<const CachedRawBlock>> rawBlocks;
    std::list<quint64> rawBlockLru;
    QHash<quint64, std::list<quint64>::iterator> rawBlockLruPos;
    quint64 rawBlockBytes = 0;

    std::atomic<quint64> probeFileOpens{0};

    std::shared_ptr<const SegmentOverview> getOverviewLocked(quint32 segIdx)
    {
        auto it = segments.constFind(segIdx);
        if (it == segments.cend()) return {};
        auto posIt = segLruPos.find(segIdx);
        if (posIt != segLruPos.end())
            segLru.splice(segLru.begin(), segLru, posIt.value());
        return *it;
    }

    void insertOverviewLocked(quint32 segIdx, const std::shared_ptr<const SegmentOverview> &ptr)
    {
        auto posIt = segLruPos.find(segIdx);
        if (posIt != segLruPos.end())
            segLru.erase(posIt.value());
        segLru.push_front(segIdx);
        segLruPos.insert(segIdx, segLru.begin());
        segments.insert(segIdx, ptr);
        while (segments.size() > kMaxOverviewEntries && !segLru.empty()) {
            const quint32 evict = segLru.back();
            segLru.pop_back();
            segLruPos.remove(evict);
            segments.remove(evict);
        }
    }

    std::shared_ptr<const CachedRawBlock> getRawBlockLocked(quint64 key)
    {
        auto it = rawBlocks.constFind(key);
        if (it == rawBlocks.cend()) return {};
        auto posIt = rawBlockLruPos.find(key);
        if (posIt != rawBlockLruPos.end())
            rawBlockLru.splice(rawBlockLru.begin(), rawBlockLru, posIt.value());
        return *it;
    }

    void putRawBlockLocked(const std::shared_ptr<const CachedRawBlock> &blk)
    {
        const quint64 sz = quint64(blk->data.size());
        if (sz == 0 || sz > kMaxRawBlockCacheBytes / 2ULL) return;
        auto existing = rawBlocks.constFind(blk->key);
        if (existing != rawBlocks.cend()) {
            rawBlockBytes -= quint64((*existing)->data.size());
            auto posIt = rawBlockLruPos.find(blk->key);
            if (posIt != rawBlockLruPos.end()) rawBlockLru.erase(posIt.value());
        }
        rawBlockLru.push_front(blk->key);
        rawBlockLruPos.insert(blk->key, rawBlockLru.begin());
        rawBlocks.insert(blk->key, blk);
        rawBlockBytes += sz;
        while (rawBlockBytes > kMaxRawBlockCacheBytes && !rawBlockLru.empty()) {
            const quint64 evict = rawBlockLru.back();
            rawBlockLru.pop_back();
            rawBlockLruPos.remove(evict);
            auto evIt = rawBlocks.find(evict);
            if (evIt != rawBlocks.end()) {
                rawBlockBytes -= quint64(evIt.value()->data.size());
                rawBlocks.erase(evIt);
            }
        }
    }
};

namespace {

QString segmentName(quint32 index)
{
    return QStringLiteral("seg-%1.bin").arg(index, 8, 10, QLatin1Char('0'));
}

QString roundName(quint32 index)
{
    return QStringLiteral("round-%1").arg(index, 8, 10, QLatin1Char('0'));
}

// Keep QFile/QDir semantics for local files and UNC shares. URL paths must
// never be canonicalized by QDir (it collapses the double slash after http:).
class RecordFile {
public:
    explicit RecordFile(const QString &path = {}) { setFileName(path); }
    void setFileName(const QString &path) {
        m_path = path;
        m_http = HttpRangeRecordClient::isHttp(path);
        if (!m_http) m_file.setFileName(path);
    }
    bool open(QIODevice::OpenMode mode) {
        if (!m_http) return m_file.open(mode);
        HttpRangeRecordClient client(m_path);
        if (m_path.endsWith(".bin") || m_path.endsWith(".ovw")) {
            m_cache = client.readRange({}, 0, 4096, &m_size, &m_error);
        } else {
            m_cache = client.readAll({}, &m_error);
            m_size = m_error.isEmpty() ? m_cache.size() : -1;
        }
        return isOpen();
    }
    bool isOpen() const { return m_http ? m_size >= 0 : m_file.isOpen(); }
    QString errorString() const { return m_http ? m_error : m_file.errorString(); }
    qint64 pos() const { return m_http ? m_pos : m_file.pos(); }
    qint64 size() const { return m_http ? m_size : m_file.size(); }
    bool atEnd() const { return m_http ? m_pos >= m_size : m_file.atEnd(); }
    bool seek(qint64 pos) {
        if (!m_http) return m_file.seek(pos);
        if (pos < 0 || pos > m_size) return false;
        m_pos = pos;
        return true;
    }
    qint64 read(char *dst, qint64 count) {
        if (!m_http) return m_file.read(dst, count);
        const auto n = qMin(count, m_size-m_pos);
        qint64 copied = 0;
        while (copied < n) {
            if (m_pos < m_start || m_pos >= m_start+m_cache.size()) {
                m_start = m_pos;
                const auto length = qBound<qint64>(4096, n-copied, 4*1024*1024);
                qint64 total = -1;
                m_cache = HttpRangeRecordClient(m_path).readRange({}, m_pos, length, &total, &m_error);
                if (m_cache.isEmpty() || total != m_size) return -1;
            }
            const qint64 take = qMin(n-copied, m_start+m_cache.size()-m_pos);
            std::memcpy(dst+copied, m_cache.constData()+(m_pos-m_start), size_t(take));
            m_pos += take;
            copied += take;
        }
        return copied;
    }
    QByteArray read(qint64 count) {
        if (!m_http) return m_file.read(count);
        QByteArray bytes(int(qMin(count, m_size-m_pos)), Qt::Uninitialized);
        return read(bytes.data(), bytes.size()) == bytes.size() ? bytes : QByteArray();
    }
    QByteArray readAll() { return m_http ? read(m_size-m_pos) : m_file.readAll(); }
    QByteArray readLine() {
        if (!m_http) return m_file.readLine();
        // Text metadata has already been fetched in full.
        const int end = m_cache.indexOf('\n', int(m_pos));
        return read(end < 0 ? m_size-m_pos : end+1-m_pos);
    }
private:
    QFile m_file;
    QString m_path, m_error;
    QByteArray m_cache;
    bool m_http = false;
    qint64 m_pos = 0, m_start = 0, m_size = -1;
};

qint64 recordFileSize(const QString &path)
{
    return HttpRangeRecordClient::isHttp(path) ? HttpRangeRecordClient(path).fileSize({})
                                               : QFileInfo(path).size();
}

class RecordDir {
public:
    explicit RecordDir(const QString &root) { setPath(root); }
    void setPath(const QString &root) {
        m_http = HttpRangeRecordClient::isHttp(root);
        m_path = m_http ? root : QDir(root).path();
    }
    QString path() const { return m_path; }
    QString filePath(const QString &name) const {
        return m_http ? HttpRangeRecordClient(m_path).fileUrl(name) : QDir(m_path).filePath(name);
    }
    bool exists(const QString &name) const {
        if (!m_http) return QDir(m_path).exists(name);
        const HttpRangeRecordClient client(m_path);
        return client.exists(name)
            || client.exists(name + QStringLiteral("/record.json"))
            || client.exists(name + QStringLiteral("/record.end"));
    }
    QStringList entryList(const QStringList &patterns, QDir::Filters flags,
                          QDir::SortFlags order = QDir::Name) const {
        if (!m_http) return QDir(m_path).entryList(patterns, flags, order);
        QStringList result;
        for (const auto &name : HttpRangeRecordClient(m_path).listEntries(flags.testFlag(QDir::Dirs)))
            if (QDir::match(patterns, name)) result.append(name);
        return result;
    }
private:
    QString m_path;
    bool m_http = false;
};

QString recordDirectory(const QString &root, quint64 id)
{
    if (HttpRangeRecordClient::isHttp(root) && id) {
        const HttpRangeRecordClient client(root);
        if (QUrl(client.fileUrl()).path() == "/files/") return client.fileUrl(QString::number(id));
    }
    return root;
}

QString readEnd(RecordFile &file, quint64 recordId, SmbReadResult &result)
{
    if (!file.open(QIODevice::ReadOnly)) return {};
    uchar p[kRecordEndBytes];
    const qint64 n = file.read(reinterpret_cast<char *>(p), kRecordEndBytes);
    if (n != kRecordEndBytes || file.size() != kRecordEndBytes)
        return QStringLiteral("record.end 长度错误");
    if (qFromLittleEndian<quint64>(p) != recordId)
        return QStringLiteral("record.end 记录号不匹配");
    result.status = qFromLittleEndian<qint32>(p + 8);
    result.segmentCount = qFromLittleEndian<quint32>(p + 12);
    result.totalPoints = qFromLittleEndian<quint64>(p + 16);
    result.hasEnd = true;
    return {};
}

QString readRoundCount(const RecordDir &dir, quint32 &count)
{
    RecordFile file(dir.filePath(QStringLiteral("rounds.done")));
    if (!file.open(QIODevice::ReadOnly)) return {};
    uchar p[4];
    if (file.read(reinterpret_cast<char *>(p), 4) != 4 || file.size() != 4)
        return QStringLiteral("触发轮次索引长度错误");
    count = qFromLittleEndian<quint32>(p);
    if (count > 99999999u) return QStringLiteral("触发轮次超出范围");
    return {};
}

QString parseSegmentHeaderBytes(const uchar *p, qint64 fileSize, SegmentHeader &header)
{
    if (std::memcmp(p, "WD22", 4) != 0)
        return QStringLiteral("分段头无效");
    const quint16 version = qFromLittleEndian<quint16>(p + 4);
    const quint16 headerLen = qFromLittleEndian<quint16>(p + 6);
    if (version != kSegmentHeaderVersion || headerLen != kSegmentHeaderBytes)
        return QStringLiteral("分段头无效");
    SegmentHeader h{};
    h.version = version;
    h.headerLen = headerLen;
    h.flags = qFromLittleEndian<quint32>(p + 8);
    h.index = qFromLittleEndian<quint32>(p + 12);
    h.recordId = qFromLittleEndian<quint64>(p + 16);
    h.channelMask = qFromLittleEndian<quint32>(p + 24);
    h.sampleRate = qFromLittleEndian<quint32>(p + 28);
    h.firstPoint = qFromLittleEndian<quint64>(p + 32);
    h.pointCount = qFromLittleEndian<quint32>(p + 40);
    h.syncUncertaintyNs = qFromLittleEndian<quint32>(p + 44);
    h.firstPointEpochNs = qFromLittleEndian<qint64>(p + 48);
    h.lastPointEpochNs = qFromLittleEndian<qint64>(p + 56);
    header = h;
    const qint64 minBodyBytes = qint64(header.pointCount) * qPopulationCount(header.channelMask) * 2 + 4;
    if (!header.channelMask || !header.sampleRate || !header.pointCount ||
        fileSize > kMaxSegmentBytes || minBodyBytes > fileSize - header.headerLen ||
        header.pointCount > std::numeric_limits<quint64>::max() - header.firstPoint)
        return QStringLiteral("分段点数或长度错误");
    return {};
}

QString readSegmentHeader(RecordFile &file, SegmentHeader &header)
{
    // 单一标准 64 字节分段头（"WD22" + version + header_len），返回时文件指针位于偏移 64。
    uchar p[kSegmentHeaderBytes];
    if (file.read(reinterpret_cast<char *>(p), kSegmentHeaderBytes) != kSegmentHeaderBytes)
        return QStringLiteral("分段头无效");
    return parseSegmentHeaderBytes(p, file.size(), header);
}

bool readSegmentHeaderFast(const QString &filePath, SegmentHeader &header, bool &hdrValid)
{
    hdrValid = false;
#ifdef Q_OS_WIN
    if (HttpRangeRecordClient::isHttp(filePath)) {
        RecordFile file(filePath);
        if (!file.open(QIODevice::ReadOnly)) return false;
        hdrValid = readSegmentHeader(file, header).isEmpty();
        return true;
    }
    HANDLE hFile = CreateFileW(reinterpret_cast<const wchar_t *>(filePath.utf16()),
                               GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER liSize{};
    uchar p[kSegmentHeaderBytes];
    DWORD bytesRead = 0;
    const BOOL gotSize = GetFileSizeEx(hFile, &liSize);
    const BOOL gotHdr = ReadFile(hFile, p, kSegmentHeaderBytes, &bytesRead, nullptr);
    CloseHandle(hFile);
    if (gotSize && gotHdr && bytesRead == DWORD(kSegmentHeaderBytes)) {
        hdrValid = parseSegmentHeaderBytes(p, qint64(liSize.QuadPart), header).isEmpty();
    }
    return true;
#else
    RecordFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) return false;
    hdrValid = readSegmentHeader(file, header).isEmpty();
    return true;
#endif
}

QString readSamples(RecordFile &file, const SegmentHeader &header, quint32 first, quint32 end,
                    quint32 wantedMask, QVector<QVector<qint16>> &channels,
                    bool validateTail = true,
                    const std::atomic_bool *cancel = nullptr,
                    bool *wasCancelled = nullptr)
{
    channels.resize(WD6522_CHANNEL_COUNT);
    const quint32 mask = wantedMask & header.channelMask;
    const auto countChannels = qPopulationCount(header.channelMask);
    const auto wantedCount = qPopulationCount(mask);
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch)
        if (mask & (1u << ch)) channels[ch].resize(int(end - first));

    const qint64 fileSize = file.size();
    quint32 position = 0;
    QByteArray raw;
    uchar countBytes[4];
    while (position < header.pointCount) {
        if (position >= end && !validateTail) break;
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (wasCancelled) *wasCancelled = true;
            return {};
        }
        if (file.read(reinterpret_cast<char *>(countBytes), 4) != 4)
            return QStringLiteral("缺少数据块点数");
        const quint32 count = qFromLittleEndian<quint32>(countBytes);
        const qint64 byteCount = qint64(count) * countChannels * 2;
        if (!count || count > kMaxBlockPoints || count > header.pointCount - position ||
            byteCount > fileSize - file.pos())
            return QStringLiteral("数据块点数或长度错误");

        const quint32 begin = qMax(first, position);
        const quint32 finish = qMin(end, position + count);
        const bool needAdvance = validateTail ||
                                 ((position + count < header.pointCount) && (position + count < end));
        if (begin < finish && mask) {
            const qint64 blockDataPos = file.pos();
            if (wantedCount * 2 < countChannels && byteCount >= 131072) {
                const quint32 slicePts = finish - begin;
                const qint64 sliceBytes = qint64(slicePts) * 2;
                quint32 slot = 0;
                for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                    const quint32 bit = 1u << ch;
                    if (!(header.channelMask & bit)) continue;
                    if (mask & bit) {
                        const qint64 targetPos = blockDataPos +
                            (qint64(slot) * count + qint64(begin - position)) * 2;
                        if (file.pos() != targetPos && !file.seek(targetPos))
                            return QStringLiteral("无法定位通道数据偏移");
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                        if (file.read(reinterpret_cast<char *>(channels[ch].data() + (begin - first)),
                                      sliceBytes) != sliceBytes)
                            return QStringLiteral("通道数据块读取不完整");
#else
                        if (raw.size() < int(sliceBytes)) raw.resize(int(sliceBytes));
                        if (file.read(raw.data(), sliceBytes) != sliceBytes)
                            return QStringLiteral("通道数据块读取不完整");
                        qFromLittleEndian<quint16>(raw.constData(), slicePts,
                                                  channels[ch].data() + (begin - first));
#endif
                    }
                    ++slot;
                }
                if (needAdvance && file.pos() != blockDataPos + byteCount &&
                    !file.seek(blockDataPos + byteCount))
                    return QStringLiteral("无法定位下一数据块");
            } else {
                if (raw.size() < int(byteCount)) raw.resize(int(byteCount));
                if (file.read(raw.data(), byteCount) != byteCount)
                    return QStringLiteral("数据块读取不完整");
                const quint32 slicePts = finish - begin;
                quint32 slot = 0;
                for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                    const quint32 bit = 1u << ch;
                    if (!(header.channelMask & bit)) continue;
                    if (mask & bit) {
                        const qint64 offset = (qint64(slot) * count + qint64(begin - position)) * 2;
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                        std::memcpy(channels[ch].data() + (begin - first),
                                    raw.constData() + offset, size_t(slicePts) * 2);
#else
                        qFromLittleEndian<quint16>(raw.constData() + offset, slicePts,
                                                  channels[ch].data() + (begin - first));
#endif
                    }
                    ++slot;
                }
            }
        } else if (needAdvance) {
            if (!file.seek(file.pos() + byteCount))
                return QStringLiteral("无法定位数据块");
        }
        position += count;
    }
    if (validateTail && position >= header.pointCount && file.pos() != fileSize)
        return QStringLiteral("分段尾部存在多余数据");
    return {};
}

// 索引化随机读取（带分段块偏移索引 + 48 MiB 原始块 LRU 缓存），用于无尾校验的交互视窗与测量
std::shared_ptr<const SegmentBlockIndex> acquireSegmentBlockIndex(
    const SmbReplayRecording &record, const SmbReplaySegment &seg,
    RecordFile &lazyFile, QString &problem)
{
    if (record.overviewCache) {
        QMutexLocker lock(&record.overviewCache->mutex);
        auto it = record.overviewCache->blockIndices.constFind(seg.index);
        if (it != record.overviewCache->blockIndices.cend())
            return *it;
    }
    const auto &info = record.info;
    if (!lazyFile.isOpen()) {
        lazyFile.setFileName(seg.filePath);
        if (!lazyFile.open(QIODevice::ReadOnly)) {
            problem = lazyFile.errorString();
            return {};
        }
    } else if (!lazyFile.seek(0)) {
        problem = lazyFile.errorString();
        return {};
    }
    auto idx = std::make_shared<SegmentBlockIndex>();
    problem = readSegmentHeader(lazyFile, idx->header);
    if (problem.isEmpty() &&
        (idx->header.recordId != info.recordId || idx->header.index != seg.index ||
         idx->header.firstPoint != seg.firstPoint || idx->header.pointCount != seg.pointCount ||
         idx->header.channelMask != info.channelMask || idx->header.sampleRate != info.sampleRate)) {
        problem = QStringLiteral("文件头发生变化");
    }
    if (!problem.isEmpty()) return {};

    idx->fileSize = lazyFile.size();
    const quint32 countChannels = qPopulationCount(idx->header.channelMask);
    quint32 position = 0;
    uchar countBytes[4];
    while (position < idx->header.pointCount) {
        if (lazyFile.read(reinterpret_cast<char *>(countBytes), 4) != 4) {
            problem = QStringLiteral("缺少数据块点数");
            return {};
        }
        const quint32 count = qFromLittleEndian<quint32>(countBytes);
        const qint64 dataOffset = lazyFile.pos();
        const qint64 byteCount = qint64(count) * countChannels * 2;
        if (!count || count > kMaxBlockPoints || count > idx->header.pointCount - position ||
            byteCount > idx->fileSize - dataOffset) {
            problem = QStringLiteral("数据块点数或长度错误");
            return {};
        }
        idx->blocks.append(SegmentBlockEntry{position, count, dataOffset});
        position += count;
        if (position < idx->header.pointCount && !lazyFile.seek(dataOffset + byteCount)) {
            problem = QStringLiteral("无法定位数据块");
            return {};
        }
    }
    idx->complete = true;
    if (record.overviewCache) {
        QMutexLocker lock(&record.overviewCache->mutex);
        record.overviewCache->blockIndices.insert(seg.index, idx);
    }
    return idx;
}

QString readSamplesIndexed(const SmbReplayRecording &record, const SmbReplaySegment &seg,
                           quint32 first, quint32 end, quint32 wantedMask,
                           QVector<QVector<qint16>> &channels,
                           const std::atomic_bool *cancel, bool *wasCancelled)
{
    RecordFile file;
    QString problem;
    const auto idx = acquireSegmentBlockIndex(record, seg, file, problem);
    if (!idx) return problem;

    const SegmentHeader &header = idx->header;
    channels.resize(WD6522_CHANNEL_COUNT);
    const quint32 mask = wantedMask & header.channelMask;
    const quint32 countChannels = qPopulationCount(header.channelMask);
    const quint32 wantedCount = qPopulationCount(mask);
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch)
        if (mask & (1u << ch)) channels[ch].resize(int(end - first));
    if (!mask || end <= first) return {};

    const auto &blocks = idx->blocks;
    auto it = std::lower_bound(blocks.cbegin(), blocks.cend(), first,
        [](const SegmentBlockEntry &b, quint32 pt) { return b.firstPt + b.count <= pt; });

    for (; it != blocks.cend() && it->firstPt < end; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (wasCancelled) *wasCancelled = true;
            return {};
        }
        const quint32 bi = quint32(it - blocks.cbegin());
        const quint32 begin = qMax(first, it->firstPt);
        const quint32 finish = qMin(end, it->firstPt + it->count);
        const quint32 slicePts = finish - begin;
        if (!slicePts) continue;

        const quint64 cacheKey = (quint64(seg.index) << 32) | quint64(bi);
        std::shared_ptr<const CachedRawBlock> cached;
        if (record.overviewCache) {
            QMutexLocker lock(&record.overviewCache->mutex);
            cached = record.overviewCache->getRawBlockLocked(cacheKey);
        }

        const qint64 byteCount = qint64(it->count) * countChannels * 2;
        if (!cached) {
            if (!file.isOpen()) {
                file.setFileName(seg.filePath);
                if (!file.open(QIODevice::ReadOnly)) return file.errorString();
            }
            const bool cacheWholeBlock = record.overviewCache &&
                quint64(byteCount) <= SmbOverviewCache::kMaxRawBlockCacheBytes / 2ULL &&
                (wantedCount * 2u >= countChannels || byteCount <= 4LL * 1024LL * 1024LL);
            if (cacheWholeBlock) {
                auto blk = std::make_shared<CachedRawBlock>();
                blk->key = cacheKey;
                blk->count = it->count;
                blk->channelMask = header.channelMask;
                blk->data.resize(int(byteCount));
                if (!file.seek(it->dataOffset))
                    return QStringLiteral("无法定位数据块");
                if (file.read(blk->data.data(), byteCount) != byteCount)
                    return QStringLiteral("数据块读取不完整");
                {
                    QMutexLocker lock(&record.overviewCache->mutex);
                    record.overviewCache->putRawBlockLocked(blk);
                }
                cached = std::move(blk);
            } else {
                const qint64 sliceBytes = qint64(slicePts) * 2;
                quint32 slot = 0;
                for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                    const quint32 bit = 1u << ch;
                    if (!(header.channelMask & bit)) continue;
                    if (mask & bit) {
                        const qint64 targetPos = it->dataOffset +
                            (qint64(slot) * it->count + qint64(begin - it->firstPt)) * 2;
                        if (file.pos() != targetPos && !file.seek(targetPos))
                            return QStringLiteral("无法定位通道数据偏移");
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                        if (file.read(reinterpret_cast<char *>(channels[ch].data() + (begin - first)),
                                      sliceBytes) != sliceBytes)
                            return QStringLiteral("通道数据块读取不完整");
#else
                        QByteArray tmp(int(sliceBytes), Qt::Uninitialized);
                        if (file.read(tmp.data(), sliceBytes) != sliceBytes)
                            return QStringLiteral("通道数据块读取不完整");
                        qFromLittleEndian<quint16>(tmp.constData(), slicePts,
                                                  channels[ch].data() + (begin - first));
#endif
                    }
                    ++slot;
                }
                continue;
            }
        }

        quint32 slot = 0;
        for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
            const quint32 bit = 1u << ch;
            if (!(header.channelMask & bit)) continue;
            if (mask & bit) {
                const qint64 offset = (qint64(slot) * it->count + qint64(begin - it->firstPt)) * 2;
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                std::memcpy(channels[ch].data() + (begin - first),
                            cached->data.constData() + offset, size_t(slicePts) * 2);
#else
                qFromLittleEndian<quint16>(cached->data.constData() + offset, slicePts,
                                          channels[ch].data() + (begin - first));
#endif
            }
            ++slot;
        }
    }
    return {};
}

// 零中间拷贝中倍缩放降采样：直接从缓存原始块 SIMD 折叠 min/max 到目标桶
QString readMidZoomSpanIndexed(const SmbReplayRecording &record, const SmbReplaySegment &seg,
                               quint32 first, quint32 end, quint32 wantMask,
                               quint32 bucketPts, SmbReplaySpan &outSpan,
                               const std::atomic_bool *cancel, bool *wasCancelled)
{
    RecordFile file;
    QString problem;
    const auto idx = acquireSegmentBlockIndex(record, seg, file, problem);
    if (!idx) return problem;

    const SegmentHeader &header = idx->header;
    const quint32 mask = wantMask & header.channelMask;
    const quint32 countChannels = qPopulationCount(header.channelMask);
    const quint32 wantedCount = qPopulationCount(mask);
    const quint32 rawLen = end - first;
    const quint32 bCount = (rawLen + bucketPts - 1u) / bucketPts;

    outSpan.firstPoint = seg.firstPoint + first;
    outSpan.pointCount = rawLen;
    outSpan.bucketPoints = bucketPts;
    outSpan.channels.resize(WD6522_CHANNEL_COUNT);
    if (!mask || rawLen == 0) return {};

    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (!(mask & (1u << ch))) continue;
        QVector<qint16> pairs(int(bCount * 2u));
        qint16 *d = pairs.data();
        for (quint32 b = 0; b < bCount; ++b) {
            d[b * 2u] = std::numeric_limits<qint16>::max();
            d[b * 2u + 1u] = std::numeric_limits<qint16>::min();
        }
        outSpan.channels[ch] = std::move(pairs);
    }

    const auto foldSlice = [&](quint32 ch, const qint16 *src, quint32 relStart, quint32 count) {
        ScopeSimd::foldBucketsI16(src, relStart, count, bucketPts, outSpan.channels[ch].data());
    };

    const auto &blocks = idx->blocks;
    auto it = std::lower_bound(blocks.cbegin(), blocks.cend(), first,
        [](const SegmentBlockEntry &b, quint32 pt) { return b.firstPt + b.count <= pt; });
    QVector<qint16> tmpSlice;

    for (; it != blocks.cend() && it->firstPt < end; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (wasCancelled) *wasCancelled = true;
            return {};
        }
        const quint32 bi = quint32(it - blocks.cbegin());
        const quint32 begin = qMax(first, it->firstPt);
        const quint32 finish = qMin(end, it->firstPt + it->count);
        const quint32 slicePts = finish - begin;
        if (!slicePts) continue;

        const quint64 cacheKey = (quint64(seg.index) << 32) | quint64(bi);
        std::shared_ptr<const CachedRawBlock> cached;
        if (record.overviewCache) {
            QMutexLocker lock(&record.overviewCache->mutex);
            cached = record.overviewCache->getRawBlockLocked(cacheKey);
        }

        const qint64 byteCount = qint64(it->count) * countChannels * 2;
        if (!cached) {
            if (!file.isOpen()) {
                file.setFileName(seg.filePath);
                if (!file.open(QIODevice::ReadOnly)) return file.errorString();
            }
            const bool cacheWholeBlock = record.overviewCache &&
                quint64(byteCount) <= SmbOverviewCache::kMaxRawBlockCacheBytes / 2ULL &&
                (wantedCount * 2u >= countChannels || byteCount <= 4LL * 1024LL * 1024LL);
            if (cacheWholeBlock) {
                auto blk = std::make_shared<CachedRawBlock>();
                blk->key = cacheKey;
                blk->count = it->count;
                blk->channelMask = header.channelMask;
                blk->data.resize(int(byteCount));
                if (!file.seek(it->dataOffset))
                    return QStringLiteral("无法定位数据块");
                if (file.read(blk->data.data(), byteCount) != byteCount)
                    return QStringLiteral("数据块读取不完整");
                {
                    QMutexLocker lock(&record.overviewCache->mutex);
                    record.overviewCache->putRawBlockLocked(blk);
                }
                cached = std::move(blk);
            } else {
                const qint64 sliceBytes = qint64(slicePts) * 2;
                if (tmpSlice.size() < int(slicePts)) tmpSlice.resize(int(slicePts));
                quint32 slot = 0;
                for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                    const quint32 bit = 1u << ch;
                    if (!(header.channelMask & bit)) continue;
                    if (mask & bit) {
                        const qint64 targetPos = it->dataOffset +
                            (qint64(slot) * it->count + qint64(begin - it->firstPt)) * 2;
                        if (file.pos() != targetPos && !file.seek(targetPos))
                            return QStringLiteral("无法定位通道数据偏移");
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                        if (file.read(reinterpret_cast<char *>(tmpSlice.data()), sliceBytes) != sliceBytes)
                            return QStringLiteral("通道数据块读取不完整");
#else
                        QByteArray tmpRaw(int(sliceBytes), Qt::Uninitialized);
                        if (file.read(tmpRaw.data(), sliceBytes) != sliceBytes)
                            return QStringLiteral("通道数据块读取不完整");
                        qFromLittleEndian<quint16>(tmpRaw.constData(), slicePts, tmpSlice.data());
#endif
                        foldSlice(ch, tmpSlice.constData(), begin - first, slicePts);
                    }
                    ++slot;
                }
                continue;
            }
        }

        quint32 slot = 0;
        for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
            const quint32 bit = 1u << ch;
            if (!(header.channelMask & bit)) continue;
            if (mask & bit) {
                const qint64 offset = (qint64(slot) * it->count + qint64(begin - it->firstPt)) * 2;
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                const qint16 *srcPtr = reinterpret_cast<const qint16 *>(cached->data.constData() + offset);
                foldSlice(ch, srcPtr, begin - first, slicePts);
#else
                if (tmpSlice.size() < int(slicePts)) tmpSlice.resize(int(slicePts));
                qFromLittleEndian<quint16>(cached->data.constData() + offset, slicePts, tmpSlice.data());
                foldSlice(ch, tmpSlice.constData(), begin - first, slicePts);
#endif
            }
            ++slot;
        }
    }
    return {};
}

QString overviewSidecarPath(const QString &segPath)
{
    if (segPath.endsWith(QLatin1String(".bin"), Qt::CaseInsensitive))
        return segPath.left(segPath.size() - 4) + QStringLiteral(".ovw");
    return {};
}

QString overviewDiskCacheDir()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (base.isEmpty()) base = QDir::tempPath();
    return base + QStringLiteral("/WD6522ScopeV3/ovw_cache");
}

QString overviewDiskCachePath(const SmbReplaySegment &seg, const SmbRecordInfo &info, qint64 segFileSize)
{
    const QString key = QStringLiteral("%1|%2|%3|%4|%5")
        .arg(QDir::fromNativeSeparators(seg.filePath))
        .arg(segFileSize)
        .arg(info.recordId)
        .arg(seg.index)
        .arg(seg.pointCount);
    const QByteArray digest = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex();
    return overviewDiskCacheDir() + QLatin1Char('/') + QString::fromLatin1(digest) + QStringLiteral(".ovw");
}

bool readOverviewFile(const QString &path, quint64 recordId, quint32 segIndex,
                      quint64 firstPoint, quint32 pointCount, quint32 channelMask,
                      SegmentOverview &out)
{
    RecordFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray header = file.read(kOverviewHeaderBytes);
    if (header.size() != kOverviewHeaderBytes || !header.startsWith("WDOV")) return false;
    const auto *p = reinterpret_cast<const uchar *>(header.constData());
    const quint16 version = qFromLittleEndian<quint16>(p + 4);
    const quint16 hdrSize = qFromLittleEndian<quint16>(p + 6);
    const quint64 hdrRecId = qFromLittleEndian<quint64>(p + 8);
    const quint32 hdrIdx = qFromLittleEndian<quint32>(p + 16);
    const quint32 hdrMask = qFromLittleEndian<quint32>(p + 20);
    const quint64 hdrFirstPt = qFromLittleEndian<quint64>(p + 24);
    const quint32 hdrPts = qFromLittleEndian<quint32>(p + 32);
    const quint32 hdrBucketPts = qFromLittleEndian<quint32>(p + 36);
    const quint32 hdrBucketCnt = qFromLittleEndian<quint32>(p + 40);
    if (version != kOverviewVersion || hdrSize != kOverviewHeaderBytes ||
        hdrRecId != recordId || hdrIdx != segIndex || hdrMask != channelMask ||
        hdrFirstPt != firstPoint || hdrPts != pointCount ||
        hdrBucketPts != SmbOverviewBucketPoints || hdrBucketCnt == 0 ||
        hdrBucketCnt != (pointCount + hdrBucketPts - 1u) / hdrBucketPts)
        return false;

    const quint32 chCount = qPopulationCount(channelMask);
    const qint64 expectedPayload = qint64(chCount) * hdrBucketCnt * 2 * 2;
    if (file.size() != qint64(kOverviewHeaderBytes) + expectedPayload) return false;
    const QByteArray payload = file.read(expectedPayload);
    if (payload.size() != expectedPayload) return false;

    out = {};
    out.firstPoint = firstPoint;
    out.pointCount = pointCount;
    out.bucketPoints = hdrBucketPts;
    out.bucketCount = hdrBucketCnt;
    out.channelMask = channelMask;
    out.isProbe = false;
    out.channels.resize(WD6522_CHANNEL_COUNT);

    const qint64 rowBytes = qint64(hdrBucketCnt) * 2 * 2;
    quint32 slot = 0;
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (!(channelMask & (1u << ch))) continue;
        QVector<qint16> pairs(int(hdrBucketCnt * 2));
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
        std::memcpy(pairs.data(), payload.constData() + qint64(slot) * rowBytes, size_t(rowBytes));
#else
        qFromLittleEndian<quint16>(payload.constData() + qint64(slot) * rowBytes,
                                  int(hdrBucketCnt * 2), pairs.data());
#endif
        out.channels[ch] = std::move(pairs);
        ++slot;
    }
    buildOverviewL2(out);
    return true;
}

void pruneOverviewDiskCache()
{
    static QMutex s_pruneMutex;
    static std::atomic<quint32> s_writeCount{0};
    const quint32 count = s_writeCount.fetch_add(1, std::memory_order_relaxed);
    if (count != 0 && (count % 16u) != 0u) return;
    if (!s_pruneMutex.tryLock()) return;
    struct Guard {
        QMutex *m;
        ~Guard() { m->unlock(); }
    } guard{&s_pruneMutex};

    const QDir dir(overviewDiskCacheDir());
    if (!dir.exists()) return;
    const QFileInfoList entries = dir.entryInfoList({QStringLiteral("*.ovw")}, QDir::Files);
    quint64 totalBytes = 0;
    struct CacheEntry {
        QString path;
        qint64 mtimeMs;
        quint64 size;
    };
    QVector<CacheEntry> list;
    list.reserve(entries.size());
    for (const QFileInfo &fi : entries) {
        const quint64 sz = quint64(qMax<qint64>(0, fi.size()));
        totalBytes += sz;
        list.append({fi.absoluteFilePath(), fi.lastModified().toMSecsSinceEpoch(), sz});
    }
    if (totalBytes <= kMaxOvwDiskCacheBytes) return;
    std::sort(list.begin(), list.end(), [](const CacheEntry &a, const CacheEntry &b) {
        return a.mtimeMs < b.mtimeMs;
    });
    for (const CacheEntry &e : list) {
        if (totalBytes <= kTargetOvwDiskCacheBytes) break;
        if (QFile::remove(e.path)) {
            totalBytes = (totalBytes > e.size) ? (totalBytes - e.size) : 0ULL;
        }
    }
}

void writeOverviewFile(const QString &path, quint64 recordId, quint32 segIndex,
                       const SegmentOverview &ovw)
{
    if (ovw.isProbe || !ovw.bucketCount || !ovw.channelMask) return;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return;

    uchar header[kOverviewHeaderBytes]{};
    header[0] = 'W'; header[1] = 'D'; header[2] = 'O'; header[3] = 'V';
    qToLittleEndian<quint16>(kOverviewVersion, header + 4);
    qToLittleEndian<quint16>(kOverviewHeaderBytes, header + 6);
    qToLittleEndian<quint64>(recordId, header + 8);
    qToLittleEndian<quint32>(segIndex, header + 16);
    qToLittleEndian<quint32>(ovw.channelMask, header + 20);
    qToLittleEndian<quint64>(ovw.firstPoint, header + 24);
    qToLittleEndian<quint32>(ovw.pointCount, header + 32);
    qToLittleEndian<quint32>(ovw.bucketPoints, header + 36);
    qToLittleEndian<quint32>(ovw.bucketCount, header + 40);
    if (file.write(reinterpret_cast<const char *>(header), kOverviewHeaderBytes) != kOverviewHeaderBytes)
        return;

    const int pairCount = int(ovw.bucketCount * 2);
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
    const qint64 rowBytes = qint64(pairCount) * 2;
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (!(ovw.channelMask & (1u << ch))) continue;
        const auto &src = ovw.channels.at(ch);
        if (src.size() != pairCount) return;
        if (file.write(reinterpret_cast<const char *>(src.constData()), rowBytes) != rowBytes) return;
    }
#else
    QByteArray rowBuf(pairCount * 2, Qt::Uninitialized);
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (!(ovw.channelMask & (1u << ch))) continue;
        const auto &src = ovw.channels.at(ch);
        if (src.size() != pairCount) return;
        qToLittleEndian<quint16>(reinterpret_cast<const quint16 *>(src.constData()),
                                pairCount, rowBuf.data());
        if (file.write(rowBuf) != rowBuf.size()) return;
    }
#endif
    if (file.commit())
        pruneOverviewDiskCache();
}

bool buildSegmentOverviewFromBin(const SmbReplaySegment &seg, const SmbRecordInfo &info,
                                 const std::atomic_bool *cancel, bool *wasCancelled,
                                 SegmentOverview &out, QString &problem)
{
    RecordFile file(seg.filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        problem = file.errorString();
        return false;
    }
    SegmentHeader header{};
    problem = readSegmentHeader(file, header);
    if (problem.isEmpty() &&
        (header.recordId != info.recordId || header.index != seg.index ||
         header.firstPoint != seg.firstPoint || header.pointCount != seg.pointCount ||
         header.channelMask != info.channelMask || header.sampleRate != info.sampleRate)) {
        problem = QStringLiteral("文件头发生变化");
    }
    if (!problem.isEmpty()) return false;

    const quint32 chCount = qPopulationCount(header.channelMask);
    const quint32 bucketCount = (header.pointCount + SmbOverviewBucketPoints - 1u) / SmbOverviewBucketPoints;
    out = {};
    out.firstPoint = seg.firstPoint;
    out.pointCount = seg.pointCount;
    out.bucketPoints = SmbOverviewBucketPoints;
    out.bucketCount = bucketCount;
    out.channelMask = header.channelMask;
    out.isProbe = false;
    out.channels.resize(WD6522_CHANNEL_COUNT);
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (header.channelMask & (1u << ch))
            out.channels[ch].resize(int(bucketCount * 2));
    }

    const qint64 fileSize = file.size();
    quint32 position = 0;
    QByteArray raw;
    uchar countBytes[4];
    while (position < header.pointCount) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (wasCancelled) *wasCancelled = true;
            return false;
        }
        if (file.read(reinterpret_cast<char *>(countBytes), 4) != 4) {
            problem = QStringLiteral("缺少数据块点数");
            return false;
        }
        const quint32 count = qFromLittleEndian<quint32>(countBytes);
        const qint64 byteCount = qint64(count) * chCount * 2;
        if (!count || count > kMaxBlockPoints || count > header.pointCount - position ||
            byteCount > fileSize - file.pos()) {
            problem = QStringLiteral("数据块点数或长度错误");
            return false;
        }
        if (raw.size() < int(byteCount)) raw.resize(int(byteCount));
        if (file.read(raw.data(), byteCount) != byteCount) {
            problem = QStringLiteral("数据块读取不完整");
            return false;
        }
        quint32 slot = 0;
        for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
            if (!(header.channelMask & (1u << ch))) continue;
            qint16 *dst = out.channels[ch].data();
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
            const qint16 *src16 = reinterpret_cast<const qint16 *>(raw.constData()) + qint64(slot) * count;
            quint32 i = 0;
            while (i < count) {
                const quint32 absPt = position + i;
                const quint32 b = absPt / SmbOverviewBucketPoints;
                const quint32 inBucket = absPt % SmbOverviewBucketPoints;
                const quint32 chunk = qMin<quint32>(count - i, SmbOverviewBucketPoints - inBucket);
                qint16 mn = 0, mx = 0;
                ScopeSimd::minMaxI16(src16 + i, int(chunk), mn, mx);
                if (inBucket == 0u) {
                    dst[b * 2] = mn;
                    dst[b * 2 + 1] = mx;
                } else {
                    if (mn < dst[b * 2]) dst[b * 2] = mn;
                    if (mx > dst[b * 2 + 1]) dst[b * 2 + 1] = mx;
                }
                i += chunk;
            }
#else
            const uchar *src = reinterpret_cast<const uchar *>(raw.constData()) + qint64(slot) * count * 2;
            for (quint32 i = 0; i < count; ++i) {
                const quint32 absPt = position + i;
                const quint32 b = absPt / SmbOverviewBucketPoints;
                const qint16 v = static_cast<qint16>(qFromLittleEndian<quint16>(src + i * 2));
                if ((absPt % SmbOverviewBucketPoints) == 0u) {
                    dst[b * 2] = v;
                    dst[b * 2 + 1] = v;
                } else {
                    if (v < dst[b * 2]) dst[b * 2] = v;
                    if (v > dst[b * 2 + 1]) dst[b * 2 + 1] = v;
                }
            }
#endif
            ++slot;
        }
        position += count;
    }
    if (file.pos() != fileSize) {
        problem = QStringLiteral("分段尾部存在多余数据");
        return false;
    }
    buildOverviewL2(out);
    return true;
}

bool probeSegmentCoarseOverview(const SmbReplaySegment &seg, const SmbRecordInfo &info,
                                SegmentOverview &out, QString &problem)
{
    RecordFile file(seg.filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        problem = file.errorString();
        return false;
    }
    SegmentHeader header{};
    problem = readSegmentHeader(file, header);
    if (problem.isEmpty() &&
        (header.recordId != info.recordId || header.index != seg.index ||
         header.channelMask != info.channelMask || header.sampleRate != info.sampleRate)) {
        problem = QStringLiteral("文件头发生变化");
    }
    if (!problem.isEmpty()) return false;
    const quint32 chCount = qPopulationCount(header.channelMask);
    uchar countBytes[4];
    if (file.read(reinterpret_cast<char *>(countBytes), 4) != 4) return false;
    const quint32 count = qFromLittleEndian<quint32>(countBytes);
    const qint64 blockDataPos = file.pos();
    const qint64 byteCount = qint64(count) * chCount * 2;
    if (!count || count > kMaxBlockPoints || byteCount > file.size() - blockDataPos) return false;

    const quint32 probePts = qMin<quint32>(count, 1024u);
    const bool readWhole = (count <= 4096u);
    QByteArray raw;
    if (readWhole) {
        raw.resize(int(byteCount));
        if (file.read(raw.data(), byteCount) != byteCount) return false;
    } else {
        raw.resize(int(probePts * 2u));
    }

    const quint32 bucketCount = (seg.pointCount + SmbOverviewBucketPoints - 1u) / SmbOverviewBucketPoints;
    out = {};
    out.firstPoint = seg.firstPoint;
    out.pointCount = seg.pointCount;
    out.bucketPoints = SmbOverviewBucketPoints;
    out.bucketCount = bucketCount;
    out.channelMask = header.channelMask;
    out.isProbe = true;
    out.channels.resize(WD6522_CHANNEL_COUNT);

    quint32 slot = 0;
    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
        if (!(header.channelMask & (1u << ch))) continue;
        const uchar *src = nullptr;
        quint32 nPts = probePts;
        if (readWhole) {
            src = reinterpret_cast<const uchar *>(raw.constData()) + qint64(slot) * count * 2;
            nPts = count;
        } else {
            const qint64 targetPos = blockDataPos + qint64(slot) * count * 2;
            if (file.pos() != targetPos && !file.seek(targetPos)) return false;
            if (file.read(raw.data(), qint64(probePts) * 2) != qint64(probePts) * 2) return false;
            src = reinterpret_cast<const uchar *>(raw.constData());
        }
        qint16 mn = 0, mx = 0;
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
        ScopeSimd::minMaxI16(reinterpret_cast<const qint16 *>(src), int(nPts), mn, mx);
#else
        mn = mx = static_cast<qint16>(qFromLittleEndian<quint16>(src));
        for (quint32 i = 1; i < nPts; ++i) {
            const qint16 v = static_cast<qint16>(qFromLittleEndian<quint16>(src + i * 2));
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
#endif
        QVector<qint16> pairs(int(bucketCount * 2));
        qint16 *dst = pairs.data();
        for (quint32 b = 0; b < bucketCount; ++b) {
            dst[b * 2] = mn;
            dst[b * 2 + 1] = mx;
        }
        out.channels[ch] = std::move(pairs);
        ++slot;
    }
    buildOverviewL2(out);
    return true;
}

bool acquireSegmentOverview(const SmbReplayRecording &record, const SmbReplaySegment &seg,
                            const std::atomic_bool *cancel, bool *wasCancelled,
                            int &uncachedBuilt, int maxUncachedBudget,
                            std::shared_ptr<const SegmentOverview> &outPtr, QString &problem)
{
    bool hadCachedProbe = false;
    if (record.overviewCache) {
        QMutexLocker lock(&record.overviewCache->mutex);
        auto cached = record.overviewCache->getOverviewLocked(seg.index);
        if (cached) {
            if (!cached->isProbe) {
                outPtr = std::move(cached);
                return true;
            }
            // 已有粗探针缓存：若本轮未缓存构建预算已用尽，直接返回粗探针，彻底消除 O(N²) 重复 SMB 打开！
            if (maxUncachedBudget > 0 && uncachedBuilt >= maxUncachedBudget) {
                outPtr = std::move(cached);
                return true;
            }
            hadCachedProbe = true;
        }
    }
    const auto &info = record.info;
    auto built = std::make_shared<SegmentOverview>();
    QString diskCache;
    if (!hadCachedProbe) {
        // 先检查目录内 sidecar .ovw（免一次远程 QFileInfo::size() 往返）
        const QString sidecar = overviewSidecarPath(seg.filePath);
        if (!sidecar.isEmpty() && readOverviewFile(sidecar, info.recordId, seg.index,
                                                   seg.firstPoint, seg.pointCount, info.channelMask, *built)) {
            if (record.overviewCache) {
                QMutexLocker lock(&record.overviewCache->mutex);
                record.overviewCache->insertOverviewLocked(seg.index, built);
            }
            outPtr = std::move(built);
            return true;
        }
        const qint64 segFileSize = recordFileSize(seg.filePath);
        diskCache = overviewDiskCachePath(seg, info, segFileSize);
        if (readOverviewFile(diskCache, info.recordId, seg.index,
                             seg.firstPoint, seg.pointCount, info.channelMask, *built)) {
            if (record.overviewCache) {
                QMutexLocker lock(&record.overviewCache->mutex);
                record.overviewCache->insertOverviewLocked(seg.index, built);
            }
            outPtr = std::move(built);
            return true;
        }
        if (maxUncachedBudget > 0 && uncachedBuilt >= maxUncachedBudget) {
            if (record.overviewCache)
                record.overviewCache->probeFileOpens.fetch_add(1, std::memory_order_relaxed);
            if (!probeSegmentCoarseOverview(seg, info, *built, problem))
                return false;
            if (record.overviewCache) {
                QMutexLocker lock(&record.overviewCache->mutex);
                // 仅在尚无正式 .ovw 时存入粗探针，待后续轮次建完正式 .ovw 后自动覆盖
                if (!record.overviewCache->segments.contains(seg.index))
                    record.overviewCache->insertOverviewLocked(seg.index, built);
            }
            outPtr = std::move(built);
            return true;
        }
    }
    if (!buildSegmentOverviewFromBin(seg, info, cancel, wasCancelled, *built, problem))
        return false;
    ++uncachedBuilt;
    if (diskCache.isEmpty()) {
        const qint64 segFileSize = recordFileSize(seg.filePath);
        diskCache = overviewDiskCachePath(seg, info, segFileSize);
    }
    writeOverviewFile(diskCache, info.recordId, seg.index, *built);
    if (record.overviewCache) {
        QMutexLocker lock(&record.overviewCache->mutex);
        record.overviewCache->insertOverviewLocked(seg.index, built);
    }
    outPtr = std::move(built);
    return true;
}


bool jsonUint32(const QJsonValue &value, quint32 &result)
{
    const double number = value.toDouble(-1);
    if (number < 0 || number > std::numeric_limits<quint32>::max() || std::floor(number) != number)
        return false;
    result = static_cast<quint32>(number);
    return true;
}

bool jsonUint64(const QJsonValue &value, quint64 &result)
{
    if (value.isDouble()) {
        const double number = value.toDouble(-1.0);
        if (!std::isfinite(number) || number < 0.0 || number > 9007199254740991.0 ||
            std::floor(number) != number)
            return false;
        result = static_cast<quint64>(number);
        return true;
    }
    if (value.isString()) {
        bool ok = false;
        const quint64 parsed = value.toString().trimmed().toULongLong(&ok);
        if (!ok) return false;
        result = parsed;
        return true;
    }
    return false;
}

// ---- 日历换算（Howard Hinnant 算法，纯整数，无需 QDateTime） ----
qint64 floorDivI64(qint64 a, qint64 b)
{
    qint64 q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
    return q;
}

qint64 daysFromCivil(qint64 y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const qint64 era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + qint64(doe) - 719468;
}

void civilFromDays(qint64 z, int &y, unsigned &m, unsigned &d)
{
    z += 719468;
    const qint64 era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const qint64 yy = qint64(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = int(yy + (m <= 2));
}

struct ClockParts {
    int year = 1970;
    unsigned month = 1, day = 1;
    int hour = 0, minute = 0, second = 0;
    int nanos = 0;
};

ClockParts splitUtcNs(qint64 utcNs)
{
    ClockParts c;
    const qint64 sec = floorDivI64(utcNs, 1000000000LL);
    c.nanos = int((utcNs % 1000000000LL + 1000000000LL) % 1000000000LL);
    const qint64 days = floorDivI64(sec, 86400);
    const int rem = int(sec - days * 86400);
    civilFromDays(days, c.year, c.month, c.day);
    c.hour = rem / 3600;
    c.minute = (rem % 3600) / 60;
    c.second = rem % 60;
    return c;
}

QString trimmedDecimal(double value)
{
    QString text = QString::number(value, 'f', 1);
    if (text.endsWith(QLatin1String(".0"))) text.chop(2);
    return text;
}

quint8 parseTriggerEdge(const QJsonObject &trigger)
{
    const int code = trigger.value(QStringLiteral("edge_code")).toInt(0);
    if (code == 1 || code == 2 || code == 4 || code == 8) return quint8(code);
    const QJsonValue edge = trigger.value(QStringLiteral("edge"));
    if (edge.isString()) {
        const QString s = edge.toString().trimmed().toLower();
        if (s == QLatin1String("falling")) return 1;
        if (s == QLatin1String("rising")) return 2;
        if (s == QLatin1String("neg_pulse")) return 4;
        if (s == QLatin1String("pos_pulse")) return 8;
        return 0;
    }
    const int legacy = edge.toInt(0);
    return (legacy == 1 || legacy == 2 || legacy == 4 || legacy == 8) ? quint8(legacy) : quint8(0);
}

bool readRecordInfo(const QString &path, SmbRecordInfo &info)
{
    bool idOk = false;
    const auto name = path.section(QLatin1Char('/'), -1);
    info.recordId = name.toULongLong(&idOk);
    if (!idOk || !info.recordId || QString::number(info.recordId) != name) return false;
    info.directory = path;
    RecordFile file(RecordDir(info.directory).filePath(QStringLiteral("record.json")));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 262144) return false;
    const QByteArray raw = file.readAll();
    const auto object = QJsonDocument::fromJson(raw).object();
    const int schema = object.value("schema_version").toInt(0);
    const int version = object.value("version").toInt(0);
    const QJsonObject acq = object.value("acquisition").toObject();
    if ((schema != 2 && version != 2) || acq.isEmpty()) return false;
    if (object.value("record_id").toString() != QString::number(info.recordId)) return false;

    quint32 acqMode = 0, cardRange = 0;
    if (!jsonUint32(acq.value("acq_mode"), acqMode) || acqMode > 1 ||
        !jsonUint32(acq.value("card_range"), cardRange) || cardRange > FRAME_CARD_RANGE_WD7104 ||
        !jsonUint32(acq.value("sample_rate_hz"), info.sampleRate) || !info.sampleRate ||
        !jsonUint32(acq.value("channel_mask"), info.channelMask) || !info.channelMask)
        return false;

    info.cardRange = quint8(cardRange);
    info.finite = acqMode == 0;
    info.triggerRun = info.finite && acq.value("trigger_run").toBool();

    const double actual = acq.value("actual_sample_rate_hz").toDouble(0.0);
    info.actualSampleRateHz = (std::isfinite(actual) && actual > 0.0) ? actual : 0.0;
    const auto device = object.value("device").toObject();
    info.deviceId = device.value("device_id").toString();
    info.deviceMac = device.value("mac").toString();
    info.deviceHostname = device.value("hostname").toString();
    info.boardModel = device.value("board_model").toString();

    const auto time = object.value("time").toObject();
    info.timeScale = time.value("time_scale").toString(QStringLiteral("UTC")).trimmed().toUpper();
    info.taiMinusUtcS = time.value("tai_minus_utc_s").toInt(37);
    info.timeSource = time.value("time_source").toString();
    quint32 uncertainty = 0;
    if (jsonUint32(time.value("sync_uncertainty_ns"), uncertainty)) info.syncUncertaintyNs = uncertainty;
    info.startIso = time.value("start_iso").toString();
    qint64 epoch = -1;
    if (extractJsonInt64Field(raw, "start_epoch_ns", epoch) && epoch >= 0) {
        info.startEpochNs = epoch;
    } else {
        qint64 isoUtc = 0;
        if (parseUtcIsoNs(info.startIso, isoUtc))
            info.startEpochNs = info.timeScale == QLatin1String("TAI")
                ? isoUtc + qint64(info.taiMinusUtcS) * 1000000000LL : isoUtc;
    }
    if (info.startEpochNs >= 0) {
        const qint64 utcNs = info.toUtcEpochNs(info.startEpochNs);
        info.startUtc = QDateTime::fromMSecsSinceEpoch(floorDivI64(utcNs, 1000000LL), Qt::UTC);
    } else {
        info.startUtc = QDateTime::fromString(object.value("start_utc").toString(), Qt::ISODate);
    }
    if (!info.startUtc.isValid() || info.startUtc.timeSpec() != Qt::UTC) return false;

    quint32 foundMask = 0;
    for (const QJsonValue &value : object.value("channels").toArray()) {
        const auto channel = value.toObject();
        quint32 ch = 0, code = 0;
        if (!jsonUint32(channel.value("ch"), ch) || ch >= WD6522_CHANNEL_COUNT ||
            !jsonUint32(channel.value("range_code"), code) || (foundMask & (1u << ch)))
            return false;
        const double scale = channel.value("scale_v_per_lsb").toDouble(0.0);
        const bool explicitScale = std::isfinite(scale) && scale > 0.0;
        const bool isWd6522 = info.boardModel.isEmpty() ||
                              info.boardModel.compare(QLatin1String("WD6522"), Qt::CaseInsensitive) == 0;
        if (!explicitScale && isWd6522 && cardRange <= 1 &&
            (cardRange == 0 ? (code < 1 || code > 6) : (code < 3 || code > 8)))
            return false;
        if (code == 0 || code > 12) return false;
        foundMask |= 1u << ch;
        info.rangeCodes[ch] = quint8(code);
        info.channelNames[ch] = channel.value("name").toString();
        const QString cpl = channel.value("coupling").toString().trimmed();
        if (!cpl.isEmpty()) info.channelCoupling[ch] = cpl;
        quint32 imp = 0;
        if (jsonUint32(channel.value("impedance_ohm"), imp) && imp > 0)
            info.channelImpedanceOhm[ch] = imp;
        if (explicitScale) {
            info.hasExplicitScale[ch] = true;
            info.scaleVPerLsb[ch] = scale;
            const double offset = channel.value("offset_v").toDouble(0.0);
            info.offsetV[ch] = std::isfinite(offset) ? offset : 0.0;
        }
    }
    if (foundMask != info.channelMask) return false;
    if (info.finite) {
        quint32 points = 0;
        if (!jsonUint32(acq.value("configured_points_per_channel"), points) || !points)
            return false;
        const auto trigger = object.value("trigger").toObject();
        const double point = trigger.value("point").toDouble(std::numeric_limits<double>::quiet_NaN());
        if (!std::isfinite(point) || std::floor(point) != point ||
            point < -double(points) || point > double(points))
            return false;
        info.configuredPoints = points;
        info.triggerPoint = qint64(point);
        qint64 trigEpoch = -1;
        if (extractJsonInt64Field(raw, "trigger_epoch_ns", trigEpoch) && trigEpoch >= 0)
            info.triggerEpochNs = trigEpoch;
        info.triggerIso = trigger.value("trigger_iso").toString();
        if (trigger.value("mode").toInt() == 1) {
            double level = trigger.value("level_uv").toDouble(std::numeric_limits<double>::quiet_NaN());
            if (!std::isfinite(level)) {
                const double levelV = trigger.value("level_v").toDouble(std::numeric_limits<double>::quiet_NaN());
                if (std::isfinite(levelV)) level = std::round(levelV * 1e6);
            }
            if (std::isfinite(level) && std::floor(level) == level &&
                level >= std::numeric_limits<qint32>::min() && level <= std::numeric_limits<qint32>::max()) {
                info.channelTrigger = true;
                info.triggerLevelUv = qint32(level);
                const int channel = trigger.value("channel").toInt(-1);
                const quint8 edge = parseTriggerEdge(trigger);
                if (channel >= 0 && channel < int(WD6522_CHANNEL_COUNT)) info.triggerChannel = channel;
                if (edge) info.triggerEdge = edge;
            }
        }
    }
    const auto integrity = object.value("integrity").toObject();
    if (!integrity.isEmpty()) {
        quint32 val = 0;
        if (jsonUint32(integrity.value("fifo_overflows"), val)) info.fifoOverflows = val;
        if (jsonUint32(integrity.value("ring_stalls"), val)) info.ringStalls = val;
        if (jsonUint32(integrity.value("fifo_hwm_permille"), val)) info.fifoHwmPermille = val;
        if (integrity.contains(QLatin1String("rate_shortfall")))
            info.rateShortfall = integrity.value(QLatin1String("rate_shortfall")).toBool(false);
    }
    loadSmbRecordChannelNames(info);
    return true;
}

void readRecordSummary(SmbRecordInfo &info)
{
    const RecordDir dir(info.directory);
    RecordFile marker(dir.filePath(QStringLiteral("record.end")));
    SmbReadResult end;
    const auto error = readEnd(marker, info.recordId, end);
    info.finalized = end.hasEnd;
    info.endStatus = error.isEmpty() ? end.status : FRAME_STATUS_IO_ERROR;
    if (info.triggerRun && end.hasEnd) {
        info.completedRounds = end.segmentCount;
    } else if (info.triggerRun) {
        quint32 count = 0;
        if (readRoundCount(dir, count).isEmpty()) info.completedRounds = count;
    }
}
}

static quint8 readTriggerEvent(const RecordDir &directory)
{
    RecordFile file(directory.filePath(QStringLiteral("trigger.event")));
    if (!file.open(QIODevice::ReadOnly)) return 0;
    const auto data = file.read(2);
    if (data.size() != 1) return 0;
    const auto event = quint8(data.at(0));
    return event <= FRAME_TRIGGER_EVENT_SOFTWARE ? event : 0;
}

SmbReadResult readSmbRecord(const SmbReadRequest &request)
{
    SmbReadResult result;
    const RecordDir dir(recordDirectory(request.directory, request.recordId));
    if (request.readEnd) {
        RecordFile marker(dir.filePath(QStringLiteral("record.end")));
        result.error = readEnd(marker, request.recordId, result);
        if (!result.error.isEmpty()) return result;
        if (result.hasEnd && !request.triggerRunPoints) result.triggerEvent = readTriggerEvent(dir);
    }
    if (request.endOnly) return result;
    if (request.triggerRunPoints) {
        quint32 round = result.hasEnd ? result.segmentCount : request.notifiedRound;
        if (!result.hasEnd && request.readEnd) {
            quint32 published = 0;
            result.error = readRoundCount(dir, published);
            if (!result.error.isEmpty()) return result;
            round = qMax(round, published);
        }
        if (round > 99999999u || (result.hasEnd &&
            (round < request.lastRound || result.totalPoints != quint64(round) * request.triggerRunPoints))) {
            result.error = QStringLiteral("触发轮次数或点数不匹配");
            return result;
        }
        if (round <= request.lastRound) return result;
        SmbRecordInfo info;
        info.directory = request.directory;
        info.recordId = request.recordId;
        info.channelMask = request.channelMask;
        info.sampleRate = request.sampleRate;
        info.finite = info.triggerRun = true;
        info.configuredPoints = request.triggerRunPoints;
        info.completedRounds = round;
        const auto recording = openSmbReplay(info, round);
        if (!recording.complete || !recording.error.isEmpty()) {
            // A running share can expose a newly published directory on the next poll.
            if (result.hasEnd)
                result.error = recording.error.isEmpty() ? recording.warning : recording.error;
            return result;
        }
        const quint64 retained = qMin<quint64>(recording.totalPoints, request.previewCapacity);
        const quint32 previewMask = request.previewMask ? request.previewMask : info.channelMask;
        quint64 received = 0;
        result.channels.resize(WD6522_CHANNEL_COUNT);
        for (int ch = 0; ch < result.channels.size(); ++ch)
            if (previewMask & (1u << ch)) result.channels[ch].reserve(int(retained));
        for (quint64 first = recording.totalPoints - retained; first < recording.totalPoints;) {
            const quint64 end = qMin(recording.totalPoints, first + SmbReplayMaxWindowPoints);
            const auto window = readSmbReplayWindow(recording, first, end, previewMask);
            if (!window.warning.isEmpty()) {
                result.error = window.warning;
                return result;
            }
            for (const auto &span : window.spans) {
                received += span.pointCount;
                for (int ch = 0; ch < span.channels.size(); ++ch)
                    result.channels[ch] += span.channels[ch];
            }
            first = end;
        }
        if (received != retained) {
            result.error = QStringLiteral("触发轮次的波形数据不完整");
            return result;
        }
        result.round = round;
        result.triggerEvent = recording.triggerEvent;
        return result;
    }
    if (result.hasEnd && request.segmentIndex >= result.segmentCount) return result;
    const QString name = segmentName(request.segmentIndex);
    RecordFile file(dir.filePath(name));
    if (!file.open(QIODevice::ReadOnly)) return result;
    SegmentHeader header{};
    QString problem = readSegmentHeader(file, header);
    if (problem.isEmpty() &&
        (header.recordId != request.recordId || header.index != request.segmentIndex ||
         header.channelMask != request.channelMask || header.firstPoint != request.firstPoint ||
         header.sampleRate != request.sampleRate))
        problem = QStringLiteral("分段记录号、通道、采样率或首点不匹配");
    if (problem.isEmpty()) {
        const quint32 retained = qMin(header.pointCount, request.previewCapacity);
        problem = readSamples(file, header, header.pointCount - retained, header.pointCount,
                              request.previewMask ? request.previewMask : header.channelMask, result.channels);
    }
    if (problem.isEmpty()) result.pointsInSegment = header.pointCount;
    else result.error = QStringLiteral("%1：%2").arg(name, problem);
    return result;
}

SmbStorageInfo readSmbStorageInfo(const QString &root)
{
    SmbStorageInfo info;
    const QString trimmed = root.trimmed();
    if (trimmed.isEmpty()) {
        info.error = QStringLiteral("未配置设备共享目录");
        return info;
    }
    info.shareRoot = trimmed;
    RecordFile file(RecordDir(trimmed).filePath(QStringLiteral("storage_info.json")));
    if (!file.open(QIODevice::ReadOnly)) {
        const bool isUnc = trimmed.startsWith(QLatin1String("//")) || trimmed.startsWith(QLatin1String("\\\\"));
        if (!isUnc && QFileInfo(trimmed).isDir()) {
            const QStorageInfo storage(trimmed);
            if (storage.isValid() && storage.bytesTotal() > 0) {
                info.totalBytes = quint64(storage.bytesTotal());
                info.freeBytes = storage.bytesAvailable() > 0 ? quint64(storage.bytesAvailable()) : 0ULL;
                info.usedBytes = info.totalBytes > info.freeBytes ? info.totalBytes - info.freeBytes : 0ULL;
                info.reserveBytes = 0ULL;
                info.usableBytes = info.freeBytes;
                info.updatedUtc = QDateTime::currentDateTimeUtc();
                info.valid = true;
                return info;
            }
        }
        info.error = QStringLiteral("无法读取共享目录容量信息：%1").arg(file.errorString());
        return info;
    }
    if (file.size() <= 0 || file.size() > 16384) {
        info.error = QStringLiteral("共享目录容量信息文件大小异常");
        return info;
    }
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        info.error = QStringLiteral("容量信息 JSON 解析失败：%1").arg(parseErr.errorString());
        return info;
    }
    const QJsonObject obj = doc.object();
    if (obj.value(QStringLiteral("version")).toInt(-1) != 1 ||
        !jsonUint64(obj.value(QStringLiteral("total_bytes")), info.totalBytes) ||
        !jsonUint64(obj.value(QStringLiteral("free_bytes")), info.freeBytes) ||
        !jsonUint64(obj.value(QStringLiteral("reserve_bytes")), info.reserveBytes) ||
        !jsonUint64(obj.value(QStringLiteral("usable_bytes")), info.usableBytes)) {
        info.error = QStringLiteral("容量信息字段缺失或格式无效");
        return info;
    }
    if (!jsonUint64(obj.value(QStringLiteral("used_bytes")), info.usedBytes))
        info.usedBytes = info.totalBytes > info.freeBytes ? info.totalBytes - info.freeBytes : 0;

    const QString updatedStr = obj.value(QStringLiteral("updated_utc")).toString().trimmed();
    if (!updatedStr.isEmpty())
        info.updatedUtc = QDateTime::fromString(updatedStr, Qt::ISODate);
    info.valid = true;

#ifdef Q_OS_WIN
    if (trimmed.startsWith(QLatin1String("//")) || trimmed.startsWith(QLatin1String("\\\\"))) {
        QString unc = QDir::toNativeSeparators(trimmed);
        if (!unc.endsWith(QLatin1Char('\\'))) unc.append(QLatin1Char('\\'));
        ULARGE_INTEGER avail{}, total{}, freeTotal{};
        if (GetDiskFreeSpaceExW(reinterpret_cast<const wchar_t *>(unc.utf16()),
                                &avail, &total, &freeTotal) && total.QuadPart > 0) {
            const quint64 liveTotal = total.QuadPart;
            const quint64 liveFree = avail.QuadPart;
            if (liveTotal == info.totalBytes) {
                const qint64 deltaFree = qint64(liveFree) - qint64(info.freeBytes);
                const qint64 adjustedUsed = qint64(info.usedBytes) - deltaFree;
                info.usedBytes = adjustedUsed <= 0 ? 0ULL
                    : qMin<quint64>(quint64(adjustedUsed), liveTotal);
            } else {
                info.usedBytes = liveTotal > liveFree ? liveTotal - liveFree : 0ULL;
            }
            info.totalBytes = liveTotal;
            info.freeBytes = liveFree;
            info.usableBytes = liveFree > info.reserveBytes ? liveFree - info.reserveBytes : 0ULL;
            info.updatedUtc = QDateTime::currentDateTimeUtc();
        }
    }
#endif
    return info;
}

QString formatStorageBytes(quint64 bytes)
{
    if (bytes < 1024ULL)
        return QStringLiteral("%1 B").arg(bytes);
    static const char *const kUnits[] = {"KB", "MB", "GB", "TB"};
    double value = double(bytes) / 1024.0;
    int unitIdx = 0;
    while (value >= 1024.0 && unitIdx < 3) {
        value /= 1024.0;
        ++unitIdx;
    }
    const int decimals = value >= 100.0 ? 1 : 2;
    return QStringLiteral("%1 %2").arg(value, 0, 'f', decimals).arg(QLatin1String(kUnits[unitIdx]));
}

SmbShareListResult listRemoteSmbShares(const QString &host)
{
    SmbShareListResult result;
    QString cleanHost = host.trimmed();
    while (cleanHost.startsWith(QLatin1Char('/')) || cleanHost.startsWith(QLatin1Char('\\')))
        cleanHost.remove(0, 1);
    const int slashFwd = cleanHost.indexOf(QLatin1Char('/'));
    const int slashBack = cleanHost.indexOf(QLatin1Char('\\'));
    int slashPos = -1;
    if (slashFwd >= 0 && slashBack >= 0) slashPos = qMin(slashFwd, slashBack);
    else slashPos = qMax(slashFwd, slashBack);
    if (slashPos >= 0) cleanHost = cleanHost.left(slashPos);
    result.host = cleanHost;
    if (cleanHost.isEmpty()) {
        result.error = QStringLiteral("设备 IP 地址为空");
        return result;
    }

#ifdef Q_OS_WIN
    const QString serverUnc = QStringLiteral("\\\\") + cleanHost;
    DWORD resumeHandle = 0;
    NET_API_STATUS status = NERR_Success;
    QSet<QString> seenNames;

    do {
        LPBYTE rawBuf = nullptr;
        DWORD entriesRead = 0;
        DWORD totalEntries = 0;
        status = NetShareEnum(
            const_cast<LPWSTR>(reinterpret_cast<const wchar_t *>(serverUnc.utf16())),
            1, &rawBuf, MAX_PREFERRED_LENGTH, &entriesRead, &totalEntries, &resumeHandle);
        if (status == NERR_Success || status == ERROR_MORE_DATA) {
            const auto *entries = reinterpret_cast<const SHARE_INFO_1 *>(rawBuf);
            for (DWORD i = 0; entries && i < entriesRead; ++i) {
                const QString name = QString::fromWCharArray(
                    reinterpret_cast<const wchar_t *>(entries[i].shi1_netname)).trimmed();
                if (name.isEmpty() || name.endsWith(QLatin1Char('$'))) continue;
                const DWORD baseType = entries[i].shi1_type & 0x0FFFFFFFu;
                if (baseType != STYPE_DISKTREE || (entries[i].shi1_type & STYPE_SPECIAL)) continue;
                const QString key = name.toLower();
                if (seenNames.contains(key)) continue;
                seenNames.insert(key);

                SmbShareEntry entry;
                entry.name = name;
                entry.uncPath = QStringLiteral("//%1/%2").arg(cleanHost, name);
                entry.comment = QString::fromWCharArray(
                    reinterpret_cast<const wchar_t *>(entries[i].shi1_remark)).trimmed();
                entry.isPreferred = (name.compare(QStringLiteral("WD6522_RECORDS"), Qt::CaseInsensitive) == 0);
                result.shares.append(std::move(entry));
            }
        }
        if (rawBuf) NetApiBufferFree(rawBuf);
    } while (status == ERROR_MORE_DATA);

    if (status != NERR_Success) {
        result.error = QStringLiteral("读取 %1 共享目录失败（错误码 %2）").arg(cleanHost).arg(status);
        return result;
    }

    std::sort(result.shares.begin(), result.shares.end(), [](const SmbShareEntry &a, const SmbShareEntry &b) {
        if (a.isPreferred != b.isPreferred) return a.isPreferred;
        const bool aWd = a.name.startsWith(QLatin1String("WD6522_"), Qt::CaseInsensitive);
        const bool bWd = b.name.startsWith(QLatin1String("WD6522_"), Qt::CaseInsensitive);
        if (aWd != bWd) return aWd;
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
#else
    result.error = QStringLiteral("当前操作系统不支持 SMB 共享目录枚举");
#endif
    return result;
}

QVector<SmbRecordInfo> listSmbRecords(const QString &root, QString *error)
{
    QVector<SmbRecordInfo> records;
    if (error) error->clear();
    const bool http = HttpRangeRecordClient::isHttp(root);
    const auto path = http ? HttpRangeRecordClient(root).fileUrl() : QFileInfo(root).absoluteFilePath();
    SmbRecordInfo single;
    if (http) {
        const QString lastSeg = QUrl(path).path().section(QLatin1Char('/'), -1);
        bool segOk = false;
        const quint64 segId = lastSeg.toULongLong(&segOk);
        if (segOk && segId > 0 && QString::number(segId) == lastSeg) {
            if (readRecordInfo(path, single)) {
                readRecordSummary(single);
                return {single};
            }
            if (error) *error = QStringLiteral("无法读取 HTTP 记录：%1").arg(path);
            return {};
        }
    } else if (QFileInfo(root).isDir() && readRecordInfo(path, single)) {
        readRecordSummary(single);
        return {single};
    }
    QStringList dirs;
    if (http) {
        const HttpRangeRecordClient client(root);
        for (const auto &id : client.listRecords(error)) dirs.append(client.fileUrl(id));
    } else {
        for (const auto &d : QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
            dirs.append(d.absoluteFilePath());
    }
    if (dirs.size() >= 8) {
        const int n = dirs.size();
        QThreadPool *pool = ScopeThreadPools::replayIoPool();
        const int workers = qBound(2, pool ? pool->maxThreadCount() : 4, 4);
        std::vector<QVector<SmbRecordInfo>> partial(static_cast<size_t>(workers));
        QSemaphore done;
        struct ListTask final : public QRunnable {
            const QStringList *dirs = nullptr;
            std::vector<QVector<SmbRecordInfo>> *partial = nullptr;
            QSemaphore *done = nullptr;
            int idx = 0, begin = 0, end = 0;
            void run() override {
                QVector<SmbRecordInfo> local;
                local.reserve(end - begin);
                for (int i = begin; i < end; ++i) {
                    SmbRecordInfo info;
                    if (readRecordInfo(dirs->at(i), info)) {
                        readRecordSummary(info);
                        local.append(std::move(info));
                    }
                }
                (*partial)[size_t(idx)] = std::move(local);
                done->release();
            }
        };
        for (int t = 0; t < workers; ++t) {
            auto *task = new ListTask();
            task->setAutoDelete(true);
            task->dirs = &dirs;
            task->partial = &partial;
            task->done = &done;
            task->idx = t;
            task->begin = (n * t) / workers;
            task->end = (n * (t + 1)) / workers;
            if (!pool || !pool->tryStart(task)) {
                task->run();
                delete task;
            }
        }
        done.acquire(workers);
        int total = 0;
        for (const auto &v : partial) total += v.size();
        records.reserve(total);
        for (auto &v : partial) {
            for (auto &item : v) records.append(std::move(item));
        }
    } else {
        records.reserve(dirs.size());
        for (const QString &directory : dirs) {
            SmbRecordInfo info;
            if (readRecordInfo(directory, info)) {
                readRecordSummary(info);
                records.append(std::move(info));
            }
        }
    }
    std::sort(records.begin(), records.end(), [](const SmbRecordInfo &a, const SmbRecordInfo &b) {
        return a.recordId > b.recordId;
    });
    return records;
}

QVector<quint32> listSmbTriggerRounds(const SmbRecordInfo &info)
{
    QVector<quint32> rounds;
    if (!info.triggerRun) return rounds;

    // 快路径 1：单文件索引 rounds.csv（1 次文件读取覆盖万级轮次）
    QVector<SmbRoundMeta> indexed;
    if (readSmbRoundsIndex(info, indexed) && !indexed.isEmpty() &&
        (info.completedRounds == 0 || quint32(indexed.size()) >= info.completedRounds)) {
        rounds.reserve(indexed.size());
        for (const auto &m : indexed) rounds.append(m.round);
        return rounds;
    }

    // 快路径 2：已有记录无 rounds.csv 时，对大轮次记录通过首尾轮次目录校验跳过整目录枚举
    const RecordDir dir(info.directory);
    quint32 expected = info.completedRounds;
    if (expected == 0) {
        quint32 doneCount = 0;
        if (readRoundCount(dir, doneCount).isEmpty()) expected = doneCount;
    }
    if (expected > 32u && expected <= 99999999u &&
        dir.exists(roundName(1u)) &&
        dir.exists(roundName(expected)) &&
        !dir.exists(roundName(expected + 1u))) {
        rounds.resize(int(expected));
        for (quint32 r = 1u; r <= expected; ++r) rounds[int(r - 1u)] = r;
        return rounds;
    }

    const auto directories = dir.entryList({QStringLiteral("round-*")},
        QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
    rounds.reserve(directories.size());
    for (const auto &name : directories) {
        bool valid = false;
        const quint32 number = name.mid(6).toUInt(&valid);
        if (valid && number && number <= 99999999u && name == roundName(number))
            rounds.append(number);
    }
    return rounds;
}

bool extractJsonInt64Field(const QByteArray &raw, const char *key, qint64 &out)
{
    const QByteArray needle = QByteArray("\"") + key + QByteArray("\"");
    const int size = raw.size();
    const auto isWs = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    int from = 0;
    while (true) {
        const int pos = raw.indexOf(needle, from);
        if (pos < 0) return false;
        from = pos + needle.size();
        int i = from;
        while (i < size && isWs(raw.at(i))) ++i;
        if (i >= size || raw.at(i) != ':') continue; // 字符串值而非键名
        ++i;
        while (i < size && isWs(raw.at(i))) ++i;
        bool negative = false;
        if (i < size && raw.at(i) == '-') {
            negative = true;
            ++i;
        }
        if (i >= size || raw.at(i) < '0' || raw.at(i) > '9') return false; // null / 字符串等
        quint64 value = 0;
        while (i < size && raw.at(i) >= '0' && raw.at(i) <= '9') {
            const quint64 digit = quint64(raw.at(i) - '0');
            if (value > (std::numeric_limits<quint64>::max() - digit) / 10u) return false;
            value = value * 10u + digit;
            ++i;
        }
        if (i < size && (raw.at(i) == '.' || raw.at(i) == 'e' || raw.at(i) == 'E')) return false;
        const quint64 limit = quint64(std::numeric_limits<qint64>::max()) + (negative ? 1u : 0u);
        if (value > limit) return false;
        out = negative ? qint64(0 - value) : qint64(value);
        return true;
    }
}

bool parseUtcIsoNs(const QString &iso, qint64 &outUtcNs)
{
    static const QRegularExpression re(QStringLiteral(
        "^(\\d{4})-(\\d{2})-(\\d{2})T(\\d{2}):(\\d{2}):(\\d{2})(?:\\.(\\d{1,9}))?Z$"));
    const auto m = re.match(iso.trimmed());
    if (!m.hasMatch()) return false;
    const int year = m.captured(1).toInt();
    const unsigned month = m.captured(2).toUInt();
    const unsigned day = m.captured(3).toUInt();
    const int hour = m.captured(4).toInt(), minute = m.captured(5).toInt(), second = m.captured(6).toInt();
    if (!QDate::isValid(year, int(month), int(day)) || hour > 23 || minute > 59 || second > 59)
        return false;
    QString frac = m.captured(7);
    while (frac.size() < 9) frac.append(QLatin1Char('0'));
    const qint64 nanos = frac.isEmpty() ? 0 : frac.toLongLong();
    const qint64 days = daysFromCivil(year, month, day);
    const qint64 seconds = days * 86400 + hour * 3600 + minute * 60 + second;
    const qint64 lo = std::numeric_limits<qint64>::min(), hi = std::numeric_limits<qint64>::max();
    const qint64 minSec = floorDivI64(lo, 1000000000LL);
    if (seconds < minSec || seconds > hi / 1000000000LL ||
        (seconds == hi / 1000000000LL && nanos > hi % 1000000000LL)) return false;
    if (seconds == minSec) {
        const qint64 minNanos = 1000000000LL + lo % 1000000000LL;
        if (nanos < minNanos) return false;
        outUtcNs = lo + (nanos - minNanos);
    } else {
        outUtcNs = seconds * 1000000000LL + nanos;
    }
    return true;
}

QString formatUtcEpochNsIso(qint64 utcEpochNs)
{
    const ClockParts c = splitUtcNs(utcEpochNs);
    char buf[48];
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02d:%02d:%02d.%09dZ",
                                c.year, c.month, c.day, c.hour, c.minute, c.second, c.nanos);
    return (n > 0) ? QString::fromLatin1(buf, n) : QString();
}

QString formatUtcEpochNsClock(qint64 utcEpochNs, int fracDigits, bool appendZ)
{
    const ClockParts c = splitUtcNs(utcEpochNs);
    QString text = QStringLiteral("%1:%2:%3")
        .arg(c.hour, 2, 10, QLatin1Char('0'))
        .arg(c.minute, 2, 10, QLatin1Char('0'))
        .arg(c.second, 2, 10, QLatin1Char('0'));
    const int ms = c.nanos / 1000000;
    const int us = (c.nanos / 1000) % 1000;
    const int ns = c.nanos % 1000;
    if (fracDigits >= 3) text += QStringLiteral(".%1").arg(ms, 3, 10, QLatin1Char('0'));
    if (fracDigits >= 6) text += QStringLiteral(".%1").arg(us, 3, 10, QLatin1Char('0'));
    if (fracDigits >= 9) text += QStringLiteral(".%1").arg(ns, 3, 10, QLatin1Char('0'));
    if (appendZ) text += QLatin1Char('Z');
    return text;
}

namespace {
std::atomic<int> g_displayTzOffsetMinutes{kDisplayTimeZoneSystemLocal};

int systemLocalOffsetMinutesAt(qint64 utcEpochNs)
{
    static std::atomic<qint64> s_cachedDay{std::numeric_limits<qint64>::min()};
    static std::atomic<int> s_cachedOffsetMin{0};
    if (utcEpochNs >= 0) {
        const qint64 sec = floorDivI64(utcEpochNs, 1000000000LL);
        const qint64 day = floorDivI64(sec, 86400LL);
        if (s_cachedDay.load(std::memory_order_acquire) == day)
            return s_cachedOffsetMin.load(std::memory_order_relaxed);
        const int off = QDateTime::fromSecsSinceEpoch(sec, Qt::UTC).toLocalTime().offsetFromUtc() / 60;
        s_cachedOffsetMin.store(off, std::memory_order_relaxed);
        s_cachedDay.store(day, std::memory_order_release);
        return off;
    }
    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
    const qint64 day = floorDivI64(nowSec, 86400LL);
    if (s_cachedDay.load(std::memory_order_acquire) == day)
        return s_cachedOffsetMin.load(std::memory_order_relaxed);
    const int off = QDateTime::currentDateTime().offsetFromUtc() / 60;
    s_cachedOffsetMin.store(off, std::memory_order_relaxed);
    s_cachedDay.store(day, std::memory_order_release);
    return off;
}

QString formatOffsetShort(int offsetMin)
{
    if (offsetMin == 0) return QStringLiteral("UTC");
    const QChar sign = (offsetMin >= 0) ? QLatin1Char('+') : QLatin1Char('-');
    const int absMin = qAbs(offsetMin);
    const int h = absMin / 60;
    const int m = absMin % 60;
    if (m == 0) return QStringLiteral("UTC%1%2").arg(sign).arg(h);
    return QStringLiteral("UTC%1%2:%3").arg(sign).arg(h).arg(m, 2, 10, QLatin1Char('0'));
}

QString formatOffsetIso(int offsetMin)
{
    if (offsetMin == 0) return QStringLiteral("Z");
    const QChar sign = (offsetMin >= 0) ? QLatin1Char('+') : QLatin1Char('-');
    const int absMin = qAbs(offsetMin);
    const int h = absMin / 60;
    const int m = absMin % 60;
    return QStringLiteral("%1%2:%3")
        .arg(sign)
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'));
}
} // namespace

const QVector<DisplayTimeZonePreset> &displayTimeZonePresets()
{
    static const QVector<DisplayTimeZonePreset> kPresets = {
        {kDisplayTimeZoneSystemLocal, "LOCAL",      "跟随系统时区"},
        {0,                           "UTC",        "UTC+00:00 (世界协调时 / 伦敦)"},
        {480,                         "UTC+08:00",  "UTC+08:00 (北京 / 上海 / 台北 / 新加坡)"},
        {540,                         "UTC+09:00",  "UTC+09:00 (东京 / 首尔)"},
        {420,                         "UTC+07:00",  "UTC+07:00 (曼谷 / 雅加达)"},
        {360,                         "UTC+06:00",  "UTC+06:00 (阿拉木图 / 达卡)"},
        {330,                         "UTC+05:30",  "UTC+05:30 (新德里)"},
        {300,                         "UTC+05:00",  "UTC+05:00 (伊斯兰堡 / 塔什干)"},
        {240,                         "UTC+04:00",  "UTC+04:00 (迪拜)"},
        {180,                         "UTC+03:00",  "UTC+03:00 (莫斯科 / 利雅得)"},
        {120,                         "UTC+02:00",  "UTC+02:00 (开罗 / 雅典)"},
        {60,                          "UTC+01:00",  "UTC+01:00 (柏林 / 巴黎)"},
        {600,                         "UTC+10:00",  "UTC+10:00 (悉尼 / 墨尔本)"},
        {660,                         "UTC+11:00",  "UTC+11:00 (所罗门群岛)"},
        {720,                         "UTC+12:00",  "UTC+12:00 (奥克兰)"},
        {780,                         "UTC+13:00",  "UTC+13:00 (汤加)"},
        {840,                         "UTC+14:00",  "UTC+14:00 (基里巴斯)"},
        {-60,                         "UTC-01:00",  "UTC-01:00 (亚速尔群岛)"},
        {-120,                        "UTC-02:00",  "UTC-02:00 (南乔治亚)"},
        {-180,                        "UTC-03:00",  "UTC-03:00 (圣保罗 / 布宜诺斯艾利斯)"},
        {-240,                        "UTC-04:00",  "UTC-04:00 (圣地亚哥 / 哈利法克斯)"},
        {-300,                        "UTC-05:00",  "UTC-05:00 (纽约 / 多伦多)"},
        {-360,                        "UTC-06:00",  "UTC-06:00 (芝加哥 / 墨西哥城)"},
        {-420,                        "UTC-07:00",  "UTC-07:00 (丹佛 / 凤凰城)"},
        {-480,                        "UTC-08:00",  "UTC-08:00 (洛杉矶 / 温哥华)"},
        {-540,                        "UTC-09:00",  "UTC-09:00 (安克雷奇)"},
        {-600,                        "UTC-10:00",  "UTC-10:00 (檀香山)"},
        {-660,                        "UTC-11:00",  "UTC-11:00 (帕果帕果)"},
        {-720,                        "UTC-12:00",  "UTC-12:00 (国际换日线西)"}
    };
    return kPresets;
}

int displayTimeZoneSettingMinutes()
{
    return g_displayTzOffsetMinutes.load(std::memory_order_relaxed);
}

void setDisplayTimeZoneSettingMinutes(int offsetMinutes)
{
    if (offsetMinutes != kDisplayTimeZoneSystemLocal) {
        offsetMinutes = qBound(-720, offsetMinutes, 840);
    }
    g_displayTzOffsetMinutes.store(offsetMinutes, std::memory_order_relaxed);
}

QString displayTimeZoneSettingId()
{
    const int setting = displayTimeZoneSettingMinutes();
    if (setting == kDisplayTimeZoneSystemLocal) return QStringLiteral("LOCAL");
    if (setting == 0) return QStringLiteral("UTC");
    return QStringLiteral("UTC%1").arg(formatOffsetIso(setting));
}

bool setDisplayTimeZoneById(const QString &id)
{
    const QString s = id.trimmed().toUpper();
    if (s.isEmpty() || s == QLatin1String("LOCAL") || s == QLatin1String("SYSTEM")) {
        setDisplayTimeZoneSettingMinutes(kDisplayTimeZoneSystemLocal);
        return true;
    }
    if (s == QLatin1String("UTC") || s == QLatin1String("Z") || s == QLatin1String("GMT") ||
        s == QLatin1String("UTC+00:00") || s == QLatin1String("UTC+0") || s == QLatin1String("UTC-00:00")) {
        setDisplayTimeZoneSettingMinutes(0);
        return true;
    }
    static const QRegularExpression re(QStringLiteral("^(?:UTC|GMT)?([+-])(\\d{1,2})(?::?(\\d{2}))?$"));
    const auto m = re.match(s);
    if (!m.hasMatch()) return false;
    const int sign = (m.captured(1) == QLatin1String("-")) ? -1 : 1;
    const int hours = m.captured(2).toInt();
    const int mins = m.captured(3).isEmpty() ? 0 : m.captured(3).toInt();
    if (hours > 14 || mins >= 60) return false;
    const int total = sign * (hours * 60 + mins);
    if (total < -720 || total > 840) return false;
    setDisplayTimeZoneSettingMinutes(total);
    return true;
}

int effectiveDisplayTimeZoneOffsetMinutes(qint64 utcEpochNs)
{
    const int setting = displayTimeZoneSettingMinutes();
    if (setting == kDisplayTimeZoneSystemLocal)
        return systemLocalOffsetMinutesAt(utcEpochNs);
    return setting;
}

QString displayTimeZoneShortLabel(qint64 utcEpochNs)
{
    return formatOffsetShort(effectiveDisplayTimeZoneOffsetMinutes(utcEpochNs));
}

QString displayTimeZoneIsoSuffix(qint64 utcEpochNs)
{
    return formatOffsetIso(effectiveDisplayTimeZoneOffsetMinutes(utcEpochNs));
}

QString formatDisplayEpochNsIso(qint64 utcEpochNs)
{
    const int offMin = effectiveDisplayTimeZoneOffsetMinutes(utcEpochNs);
    const ClockParts c = splitUtcNs(utcEpochNs + qint64(offMin) * 60LL * 1000000000LL);
    return QStringLiteral("%1-%2-%3T%4:%5:%6.%7%8")
        .arg(c.year, 4, 10, QLatin1Char('0'))
        .arg(c.month, 2, 10, QLatin1Char('0'))
        .arg(c.day, 2, 10, QLatin1Char('0'))
        .arg(c.hour, 2, 10, QLatin1Char('0'))
        .arg(c.minute, 2, 10, QLatin1Char('0'))
        .arg(c.second, 2, 10, QLatin1Char('0'))
        .arg(c.nanos, 9, 10, QLatin1Char('0'))
        .arg(formatOffsetIso(offMin));
}

QString formatDisplayEpochNsClock(qint64 utcEpochNs, int fracDigits, bool appendTz)
{
    const int offMin = effectiveDisplayTimeZoneOffsetMinutes(utcEpochNs);
    const ClockParts c = splitUtcNs(utcEpochNs + qint64(offMin) * 60LL * 1000000000LL);
    QString text = QStringLiteral("%1:%2:%3")
        .arg(c.hour, 2, 10, QLatin1Char('0'))
        .arg(c.minute, 2, 10, QLatin1Char('0'))
        .arg(c.second, 2, 10, QLatin1Char('0'));
    const int ms = c.nanos / 1000000;
    const int us = (c.nanos / 1000) % 1000;
    const int ns = c.nanos % 1000;
    if (fracDigits >= 3) text += QStringLiteral(".%1").arg(ms, 3, 10, QLatin1Char('0'));
    if (fracDigits >= 6) text += QStringLiteral(".%1").arg(us, 3, 10, QLatin1Char('0'));
    if (fracDigits >= 9) text += QStringLiteral(".%1").arg(ns, 3, 10, QLatin1Char('0'));
    if (appendTz) {
        text += (offMin == 0) ? QStringLiteral("Z") : (QLatin1Char(' ') + formatOffsetShort(offMin));
    }
    return text;
}

QString formatDisplayDateTime(const QDateTime &utcDateTime, const QString &fmt)
{
    if (!utcDateTime.isValid()) return QStringLiteral("--");
    const qint64 utcNs = utcDateTime.toMSecsSinceEpoch() * 1000000LL;
    const int offMin = effectiveDisplayTimeZoneOffsetMinutes(utcNs);
    const QDateTime dt = utcDateTime.toOffsetFromUtc(offMin * 60);
    return dt.toString(fmt);
}

QString formatUncertaintyNs(quint32 ns)
{
    if (ns < 1000u) return QStringLiteral("%1 ns").arg(ns);
    if (ns < 1000000u) return QStringLiteral("%1 \u00b5s").arg(trimmedDecimal(ns / 1000.0));
    if (ns < 1000000000u) return QStringLiteral("%1 ms").arg(trimmedDecimal(ns / 1000000.0));
    return QStringLiteral("%1 s").arg(trimmedDecimal(ns / 1000000000.0));
}

QString formatTimeSourceLabel(const QString &timeSource, quint32 syncUncertaintyNs)
{
    const QString key = timeSource.trimmed().toLower();
    QString name;
    if (key == QLatin1String("ptp_hw")) name = QStringLiteral("PTP");
    else if (key == QLatin1String("pps_hw")) name = QStringLiteral("PPS");
    else if (key == QLatin1String("pc_sync")) name = QStringLiteral("上位机对时");
    else if (key == QLatin1String("local_rtc")) name = QStringLiteral("本地RTC");
    else name = key.isEmpty() ? QStringLiteral("未知时间源") : timeSource;
    if (syncUncertaintyNs > 0) name += QStringLiteral(" \u00b1%1").arg(formatUncertaintyNs(syncUncertaintyNs));
    return name;
}

SmbRoundMeta readSmbRoundMeta(const QString &recordDirectory, quint32 round)
{
    SmbRoundMeta meta;
    meta.round = round;
    const RecordDir roundDir(RecordDir(recordDirectory).filePath(roundName(round)));
    RecordFile file(roundDir.filePath(QStringLiteral("round.json")));
    if (file.open(QIODevice::ReadOnly) && file.size() <= 65536) {
        const QByteArray raw = file.readAll();
        QJsonParseError err{};
        const auto doc = QJsonDocument::fromJson(raw, &err);
        if (err.error == QJsonParseError::NoError && doc.isObject()) {
            const auto obj = doc.object();
            qint64 epoch = -1;
            if (extractJsonInt64Field(raw, "trigger_epoch_ns", epoch) && epoch >= 0) meta.triggerEpochNs = epoch;
            meta.triggerIso = obj.value("trigger_iso").toString();
            meta.triggerPoint = qint64(obj.value("trigger_point").toDouble(0.0));
            meta.triggerEvent = obj.value("trigger_event").toInt(0);
            quint64 pts = 0;
            if (jsonUint64(obj.value("points_per_channel"), pts)) meta.pointsPerChannel = pts;
            meta.timeSource = obj.value("time_source").toString();
            quint32 unc = 0;
            if (jsonUint32(obj.value("sync_uncertainty_ns"), unc)) meta.syncUncertaintyNs = unc;
            meta.valid = true;
        }
    }
    if (meta.triggerEvent == 0) {
        meta.triggerEvent = int(readTriggerEvent(roundDir));
    }
    return meta;
}

namespace {
bool parseSmbRoundsCsvFile(const QString &csvPath, const SmbRecordInfo &info,
                           QVector<SmbRoundMeta> &outRounds,
                           const std::atomic_bool *cancel)
{
    outRounds.clear();
    RecordFile file(csvPath);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const qint64 sz = file.size();
    if (sz <= 0 || sz > 64LL * 1024 * 1024) return false;
    const QByteArray raw = file.readAll();
    if (raw.isEmpty()) return false;

    const char *p = raw.constData();
    const char *const end = p + raw.size();
    const int estRows = qMax(16, int(raw.size() / 56));
    outRounds.reserve(estRows);

    bool firstLine = true;
    bool sorted = true;
    quint32 prevRound = 0;
    QByteArray cachedSrcKey;
    QString cachedSrcStr;
    int lineCounter = 0;

    while (p < end) {
        if (cancel && ((++lineCounter & 511) == 0) && cancel->load(std::memory_order_relaxed)) {
            outRounds.clear();
            return false;
        }
        const char *nl = static_cast<const char *>(std::memchr(p, '\n', size_t(end - p)));
        const char *lineEnd = nl ? nl : end;
        const char *s = p;
        p = nl ? (nl + 1) : end;
        while (lineEnd > s && (lineEnd[-1] == '\r' || lineEnd[-1] == ' ' || lineEnd[-1] == '\t')) --lineEnd;
        while (s < lineEnd && (*s == ' ' || *s == '\t')) ++s;
        if (s >= lineEnd) continue;
        if (firstLine) {
            firstLine = false;
            if (*s < '0' || *s > '9') continue;
        }

        char *next = nullptr;
        const unsigned long long rVal = std::strtoull(s, &next, 10);
        if (next == s || rVal == 0 || rVal > 99999999ULL || next >= lineEnd || *next != ',') continue;
        s = next + 1;

        const long long epochVal = std::strtoll(s, &next, 10);
        if (next == s || next >= lineEnd || *next != ',') continue;
        s = next + 1;

        const long long trigPt = std::strtoll(s, &next, 10);
        if (next == s || next >= lineEnd || *next != ',') continue;
        s = next + 1;

        const unsigned long trigEvt = std::strtoul(s, &next, 10);
        if (next == s || next >= lineEnd || *next != ',') continue;
        s = next + 1;

        const unsigned long long ptsVal = std::strtoull(s, &next, 10);
        if (next == s) continue;

        quint32 uncVal = info.syncUncertaintyNs;
        QString srcStr = info.timeSource;
        if (next < lineEnd && *next == ',') {
            s = next + 1;
            const unsigned long u = std::strtoul(s, &next, 10);
            if (next != s) uncVal = quint32(u);
            if (next < lineEnd && *next == ',') {
                s = next + 1;
                while (s < lineEnd && (*s == ' ' || *s == '\t')) ++s;
                const int srcLen = int(lineEnd - s);
                if (srcLen > 0) {
                    if (cachedSrcKey.size() == srcLen &&
                        std::memcmp(cachedSrcKey.constData(), s, size_t(srcLen)) == 0) {
                        srcStr = cachedSrcStr;
                    } else {
                        cachedSrcKey = QByteArray(s, srcLen);
                        cachedSrcStr = QString::fromLatin1(s, srcLen);
                        srcStr = cachedSrcStr;
                    }
                }
            }
        }

        SmbRoundMeta meta;
        meta.valid = true;
        meta.round = quint32(rVal);
        meta.triggerEpochNs = qint64(epochVal);
        meta.triggerPoint = qint64(trigPt);
        meta.triggerEvent = int(trigEvt);
        meta.pointsPerChannel = quint64(ptsVal);
        meta.syncUncertaintyNs = uncVal;
        meta.timeSource = srcStr;

        if (meta.round <= prevRound) sorted = false;
        prevRound = meta.round;
        outRounds.append(std::move(meta));
    }

    if (outRounds.isEmpty()) return false;
    if (!sorted) {
        std::stable_sort(outRounds.begin(), outRounds.end(),
                         [](const SmbRoundMeta &a, const SmbRoundMeta &b) { return a.round < b.round; });
        int w = 0;
        for (int i = 0; i < outRounds.size(); ++i) {
            if (w > 0 && outRounds[w - 1].round == outRounds[i].round) {
                outRounds[w - 1] = std::move(outRounds[i]);
            } else {
                if (w != i) outRounds[w] = std::move(outRounds[i]);
                ++w;
            }
        }
        outRounds.resize(w);
    }
    return !outRounds.isEmpty();
}

QString localRoundIndexCacheFilePath(const SmbRecordInfo &info)
{
    const QString cacheDir = smbLocalRoundIndexCacheDir();
    if (cacheDir.isEmpty() || info.directory.isEmpty()) return {};
    qint64 endMtime = 0;
    if (!HttpRangeRecordClient::isHttp(info.directory)) {
        const QFileInfo endFi(QDir(info.directory).filePath(QStringLiteral("record.end")));
        if (endFi.exists()) endMtime = endFi.lastModified().toMSecsSinceEpoch();
    }
    const QString key = QStringLiteral("%1|%2|%3|%4")
        .arg(QDir::fromNativeSeparators(info.directory).toLower())
        .arg(info.recordId)
        .arg(info.completedRounds)
        .arg(endMtime);
    const QByteArray hash = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex();
    return QDir(cacheDir).filePath(QString::fromLatin1(hash) + QStringLiteral(".csv"));
}

void writeLocalRoundIndexCache(const SmbRecordInfo &info, const QVector<SmbRoundMeta> &rounds)
{
    if (rounds.isEmpty() || !info.finalized) return;
    const QString path = localRoundIndexCacheFilePath(info);
    if (path.isEmpty()) return;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile sf(path);
    if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    QByteArray out;
    out.reserve(rounds.size() * 64 + 128);
    out.append("round,trigger_epoch_ns,trigger_point,trigger_event,points_per_channel,sync_uncertainty_ns,time_source\n");
    for (const auto &m : rounds) {
        const QByteArray src = m.timeSource.isEmpty() ? QByteArray("local_rtc") : m.timeSource.toLatin1();
        out.append(QByteArray::number(m.round));
        out.append(',');
        out.append(QByteArray::number(m.triggerEpochNs));
        out.append(',');
        out.append(QByteArray::number(m.triggerPoint));
        out.append(',');
        out.append(QByteArray::number(m.triggerEvent));
        out.append(',');
        out.append(QByteArray::number(m.pointsPerChannel));
        out.append(',');
        out.append(QByteArray::number(m.syncUncertaintyNs));
        out.append(',');
        out.append(src);
        out.append('\n');
    }
    if (sf.write(out) == out.size())
        (void)sf.commit();
}
} // namespace

QString smbLocalRoundIndexCacheDir()
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (base.isEmpty()) return {};
    return QDir(base).filePath(QStringLiteral("round_index_cache"));
}

void clearSmbLocalRoundIndexCache()
{
    const QString dirPath = smbLocalRoundIndexCacheDir();
    if (dirPath.isEmpty()) return;
    QDir d(dirPath);
    if (!d.exists()) return;
    for (const QFileInfo &fi : d.entryInfoList(QStringList{QStringLiteral("*.csv")}, QDir::Files))
        QFile::remove(fi.absoluteFilePath());
}

bool readSmbRoundsIndex(const SmbRecordInfo &info, QVector<SmbRoundMeta> &outRounds,
                        const std::atomic_bool *cancel)
{
    outRounds.clear();
    if (!info.triggerRun || info.directory.isEmpty()) return false;
    // 1) 记录目录原生 rounds.csv（下位机实时写入或开机补建）
    const QString nativeCsv = RecordDir(info.directory).filePath(QStringLiteral("rounds.csv"));
    if (parseSmbRoundsCsvFile(nativeCsv, info, outRounds, cancel))
        return true;
    // 2) 本地 %LOCALAPPDATA% 缓存索引（离线/只读老记录二次秒开）
    if (info.finalized) {
        const QString cachedCsv = localRoundIndexCacheFilePath(info);
        if (!cachedCsv.isEmpty() && parseSmbRoundsCsvFile(cachedCsv, info, outRounds, cancel))
            return true;
    }
    return false;
}

SmbRoundIndexLoadResult buildSmbRoundsIndexFallback(
    const SmbRecordInfo &info,
    const std::atomic_bool *cancel,
    const std::function<void(int done, int total)> &onProgress)
{
    SmbRoundIndexLoadResult res;
    if (!info.triggerRun || info.directory.isEmpty()) return res;
    if (cancel && cancel->load(std::memory_order_relaxed)) return res;

    // 优先再检查一次原生或本地缓存索引
    if (readSmbRoundsIndex(info, res.rounds, cancel) && !res.rounds.isEmpty()) {
        res.fromIndexFile = true;
        res.allMetadataLoaded = (info.completedRounds == 0 || quint32(res.rounds.size()) >= info.completedRounds);
        if (onProgress) onProgress(res.rounds.size(), res.rounds.size());
        return res;
    }

    const QVector<quint32> roundNums = listSmbTriggerRounds(info);
    const int total = roundNums.size();
    if (total == 0) return res;

    res.rounds.resize(total);
    std::atomic_int cursor{0};
    std::atomic_int doneCount{0};
    std::atomic_int lastReported{0};
    QMutex progMutex;

    const unsigned int hw = std::thread::hardware_concurrency();
    const int numThreads = qBound(1, qMin(4, int(hw ? hw : 4u)), total);
    const QString recDir = info.directory;

    auto worker = [&]() {
        while (true) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return;
            const int i = cursor.fetch_add(1, std::memory_order_relaxed);
            if (i >= total) return;
            const quint32 r = roundNums.at(i);
            SmbRoundMeta meta = readSmbRoundMeta(recDir, r);
            meta.round = r;
            if (meta.triggerPoint == 0 && !meta.valid) meta.triggerPoint = info.triggerPoint;
            if (meta.pointsPerChannel == 0) meta.pointsPerChannel = info.configuredPoints;
            if (meta.timeSource.isEmpty()) meta.timeSource = info.timeSource;
            if (meta.syncUncertaintyNs == 0) meta.syncUncertaintyNs = info.syncUncertaintyNs;
            res.rounds[i] = std::move(meta);
            const int d = doneCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (onProgress && (d == total || d - lastReported.load(std::memory_order_relaxed) >= 40)) {
                QMutexLocker lk(&progMutex);
                if (d == total || d - lastReported.load(std::memory_order_relaxed) >= 40) {
                    lastReported.store(d, std::memory_order_relaxed);
                    onProgress(d, total);
                }
            }
        }
    };

    if (numThreads == 1) {
        worker();
    } else {
        std::vector<std::thread> threads;
        threads.reserve(size_t(numThreads));
        for (int t = 0; t < numThreads; ++t) threads.emplace_back(worker);
        for (auto &th : threads) th.join();
    }

    if (cancel && cancel->load(std::memory_order_relaxed)) {
        res.rounds.clear();
        return res;
    }

    res.fromIndexFile = false;
    res.allMetadataLoaded = true;
    writeLocalRoundIndexCache(info, res.rounds);
    return res;
}

SmbRoundIndexLoadResult loadSmbTriggerRoundList(const SmbRecordInfo &info,
                                                int eagerMetaThreshold,
                                                const std::atomic_bool *cancel)
{
    SmbRoundIndexLoadResult result;
    if (!info.triggerRun || info.directory.isEmpty()) return result;
    if (cancel && cancel->load(std::memory_order_relaxed)) return result;

    // 1. 优先读取单文件索引 rounds.csv（万级轮次毫秒级完整就绪）
    if (readSmbRoundsIndex(info, result.rounds, cancel) && !result.rounds.isEmpty()) {
        result.fromIndexFile = true;
        const quint32 lastIndexed = result.rounds.last().round;
        if (info.completedRounds > lastIndexed && info.completedRounds <= 99999999u) {
            result.rounds.reserve(int(info.completedRounds));
            for (quint32 r = lastIndexed + 1u; r <= info.completedRounds; ++r) {
                SmbRoundMeta stub;
                stub.round = r;
                stub.valid = false;
                stub.triggerPoint = info.triggerPoint;
                stub.pointsPerChannel = info.configuredPoints;
                stub.timeSource = info.timeSource;
                stub.syncUncertaintyNs = info.syncUncertaintyNs;
                result.rounds.append(stub);
            }
            result.allMetadataLoaded = false;
        } else {
            result.allMetadataLoaded = true;
        }
        return result;
    }

    if (cancel && cancel->load(std::memory_order_relaxed)) return result;

    // 2. 无 rounds.csv 的存量记录：快速获取轮次列表，小记录全量预读，大记录按页懒加载
    const QVector<quint32> roundNums = listSmbTriggerRounds(info);
    result.rounds.reserve(roundNums.size());
    const bool eager = (roundNums.size() <= eagerMetaThreshold);
    for (quint32 r : roundNums) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            result.rounds.clear();
            result.allMetadataLoaded = false;
            return result;
        }
        if (eager) {
            SmbRoundMeta meta = readSmbRoundMeta(info.directory, r);
            meta.round = r;
            result.rounds.append(std::move(meta));
        } else {
            SmbRoundMeta stub;
            stub.round = r;
            stub.valid = false;
            stub.triggerPoint = info.triggerPoint;
            stub.pointsPerChannel = info.configuredPoints;
            stub.timeSource = info.timeSource;
            stub.syncUncertaintyNs = info.syncUncertaintyNs;
            result.rounds.append(stub);
        }
    }
    result.allMetadataLoaded = eager;
    return result;
}

namespace {
QVector<SmbTimeAnchor> readTimeAnchors(const QString &recordDirectory)
{
    QVector<SmbTimeAnchor> anchors;
    RecordFile file(RecordDir(recordDirectory).filePath(QStringLiteral("time_anchors.csv")));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 64LL * 1024 * 1024) return anchors;
    bool header = true;
    while (!file.atEnd()) {
        const QByteArray line = file.readLine().trimmed();
        if (line.isEmpty()) continue;
        if (header) {
            header = false;
            if (!line.isEmpty() && (line.at(0) < '0' || line.at(0) > '9')) continue;
        }
        const auto parts = line.split(',');
        if (parts.size() < 2) continue;
        bool okSample = false, okEpoch = false;
        const quint64 sample = parts.at(0).trimmed().toULongLong(&okSample);
        const qint64 epoch = parts.at(1).trimmed().toLongLong(&okEpoch);
        if (!okSample || !okEpoch) continue;
        SmbTimeAnchor a;
        a.sampleIndex = sample;
        a.epochNs = epoch;
        if (parts.size() > 3) a.uncertaintyNs = parts.at(3).trimmed().toUInt();
        if (parts.size() > 4) a.source = QString::fromLatin1(parts.at(4).trimmed());
        anchors.append(a);
    }
    std::stable_sort(anchors.begin(), anchors.end(), [](const SmbTimeAnchor &a, const SmbTimeAnchor &b) {
        return a.sampleIndex < b.sampleIndex;
    });
    QVector<SmbTimeAnchor> unique;
    for (const auto &a : anchors) {
        if (!unique.isEmpty() && unique.last().sampleIndex == a.sampleIndex) unique.last() = a;
        else unique.append(a);
    }
    return unique;
}

inline qint64 linearEpoch(double samplePos, double refPos, qint64 refEpoch, double ratePerSec)
{
    const long double dt = (long double)(samplePos - refPos) * 1000000000.0L / (long double)ratePerSec;
    return refEpoch + qint64(llroundl(dt));
}
} // namespace

bool SmbReplayRecording::samplePosToRawEpochNs(double samplePos, qint64 &rawEpochNs) const
{
    const double rate = info.effectiveSampleRateHz();
    const bool rateOk = rate > 0.0 && std::isfinite(rate);
    const auto headerValid = [](const SmbReplaySegment &s) {
        return (s.flags & FRAME_SEGMENT_FLAG_TIME_VALID) && s.firstPointEpochNs >= 0;
    };

    if (info.triggerRun) {
        if (roundMeta.valid && roundMeta.triggerEpochNs >= 0 && rateOk) {
            rawEpochNs = linearEpoch(samplePos, double(roundMeta.triggerPoint),
                                     roundMeta.triggerEpochNs, rate);
            return true;
        }
        auto it = std::upper_bound(segments.cbegin(), segments.cend(), samplePos,
            [](double pos, const SmbReplaySegment &seg) { return pos < double(seg.firstPoint); });
        if (it == segments.cbegin() && it != segments.cend()) ++it;
        while (it != segments.cbegin()) {
            const auto &seg = *--it;
            if (!headerValid(seg)) continue;
            if (seg.lastPointEpochNs > seg.firstPointEpochNs && seg.pointCount > 1) {
                const long double span = (long double)(seg.lastPointEpochNs - seg.firstPointEpochNs);
                const long double pos = (long double)(samplePos - double(seg.firstPoint));
                rawEpochNs = seg.firstPointEpochNs + qint64(llroundl(pos * span / (long double)(seg.pointCount - 1)));
                return true;
            }
            if (!rateOk) return false;
            rawEpochNs = linearEpoch(samplePos, double(seg.firstPoint), seg.firstPointEpochNs, rate);
            return true;
        }
    }

    if (timeAnchors.size() >= 2) {
        const auto it = std::upper_bound(timeAnchors.cbegin(), timeAnchors.cend(), samplePos,
            [](double pos, const SmbTimeAnchor &a) { return pos < double(a.sampleIndex); });
        int k = int(it - timeAnchors.cbegin()) - 1;
        k = qBound(0, k, int(timeAnchors.size()) - 2);
        const SmbTimeAnchor &a = timeAnchors.at(k);
        const SmbTimeAnchor &b = timeAnchors.at(k + 1);
        const long double num = (long double)(samplePos - double(a.sampleIndex)) *
                                (long double)(b.epochNs - a.epochNs);
        const long double den = (long double)(b.sampleIndex - a.sampleIndex);
        rawEpochNs = a.epochNs + qint64(llroundl(num / den));
        return true;
    }

    for (const auto &seg : segments) {
        if (!headerValid(seg)) continue;
        if (!rateOk) return false;
        rawEpochNs = linearEpoch(samplePos, double(seg.firstPoint), seg.firstPointEpochNs, rate);
        return true;
    }
    if (info.startEpochNs >= 0 && rateOk) {
        rawEpochNs = linearEpoch(samplePos, 0.0, info.startEpochNs, rate);
        return true;
    }
    return false;
}

bool SmbReplayRecording::hasAbsoluteTime() const
{
    qint64 raw = 0;
    return samplePosToRawEpochNs(0.0, raw);
}

qint64 SmbReplayRecording::samplePosToTaiEpochNs(double samplePos) const
{
    qint64 raw = 0;
    if (!samplePosToRawEpochNs(samplePos, raw)) return -1;
    if (info.timeScale.compare(QLatin1String("TAI"), Qt::CaseInsensitive) == 0) return raw;
    return raw + qint64(info.taiMinusUtcS) * 1000000000LL;
}

qint64 SmbReplayRecording::sampleIndexToTaiEpochNs(quint64 sampleIndex) const
{
    return samplePosToTaiEpochNs(double(sampleIndex));
}

qint64 SmbReplayRecording::samplePosToUtcEpochNs(double samplePos) const
{
    qint64 raw = 0;
    if (!samplePosToRawEpochNs(samplePos, raw)) return -1;
    return info.toUtcEpochNs(raw);
}

qint64 SmbReplayRecording::sampleIndexToUtcEpochNs(quint64 sampleIndex) const
{
    return samplePosToUtcEpochNs(double(sampleIndex));
}

qint64 SmbReplayRecording::baseUtcEpochNsForT0() const
{
    return samplePosToUtcEpochNs(info.finite ? double(info.triggerPoint) : 0.0);
}

quint64 smbOverviewProbeCount(const SmbReplayRecording &record)
{
    return record.overviewCache
        ? record.overviewCache->probeFileOpens.load(std::memory_order_relaxed) : 0ULL;
}

SmbReplayRecording openSmbReplay(const SmbRecordInfo &info, quint32 round,
                                 const std::atomic_bool *cancel)
{
    SmbReplayRecording recording;
    recording.info = info;
    recording.info.directory = recordDirectory(info.directory, info.recordId);
    loadSmbRecordChannelNames(recording.info);
    recording.overviewCache = std::make_shared<SmbOverviewCache>();
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        recording.error = QStringLiteral("已取消");
        return recording;
    }
    RecordDir dir(recording.info.directory);
    if (info.triggerRun) {
        if (!round) {
            if (info.completedRounds > 0u && dir.exists(roundName(1u))) {
                round = 1u;
            } else {
                recording.rounds = listSmbTriggerRounds(recording.info);
                if (recording.rounds.isEmpty()) {
                    recording.error = QStringLiteral("这次运行没有已完成的触发轮次");
                    return recording;
                }
                round = recording.rounds.first();
                recording.info.completedRounds = qMax<quint32>(
                    recording.info.completedRounds, quint32(recording.rounds.size()));
            }
        }
        if (recording.info.completedRounds == 0u) {
            quint32 doneCount = 0u;
            if (readRoundCount(dir, doneCount).isEmpty())
                recording.info.completedRounds = doneCount;
        }
        if (recording.info.completedRounds < round)
            recording.info.completedRounds = round;
        dir.setPath(dir.filePath(roundName(round)));
        recording.round = round;
        recording.roundMeta = readSmbRoundMeta(recording.info.directory, round);
    } else {
        recording.timeAnchors = readTimeAnchors(recording.info.directory);
    }
    RecordFile marker(dir.filePath(QStringLiteral("record.end")));
    SmbReadResult end;
    const QString markerError = readEnd(marker, info.recordId, end);
    if (info.triggerRun && recording.roundMeta.valid && recording.roundMeta.triggerEvent > 0) {
        recording.triggerEvent = quint8(recording.roundMeta.triggerEvent);
    } else {
        recording.triggerEvent = readTriggerEvent(dir);
    }
    recording.hasEnd = end.hasEnd;
    bool gaps = !markerError.isEmpty();

    auto validateSegmentHeader = [&](const QString &filePath, const QString &fileName,
                                     bool expectedIdxKnown, quint32 expectedIdx,
                                     SmbReplaySegment &outSeg, bool &outGap) -> bool {
        SegmentHeader header{};
        bool hdrValid = false;
        if (!readSegmentHeaderFast(filePath, header, hdrValid)) return false;
        const bool nameOk = expectedIdxKnown ? (header.index == expectedIdx)
                                             : (fileName == segmentName(header.index));
        if (!hdrValid || !nameOk || header.recordId != info.recordId ||
            header.channelMask != info.channelMask || header.sampleRate != info.sampleRate) {
            outGap = true;
            return true;
        }
        const quint64 endPoint = header.firstPoint + header.pointCount;
        if ((info.finite && endPoint > info.configuredPoints) ||
            (end.hasEnd && (header.index >= end.segmentCount || endPoint > end.totalPoints))) {
            outGap = true;
            return true;
        }
        outSeg = SmbReplaySegment{filePath, header.index, header.firstPoint, header.pointCount};
        outSeg.version = header.version;
        outSeg.flags = header.flags;
        outSeg.syncUncertaintyNs = header.syncUncertaintyNs;
        outSeg.firstPointEpochNs = header.firstPointEpochNs;
        outSeg.lastPointEpochNs = header.lastPointEpochNs;
        return true;
    };

    bool usedDirectSegs = false;
    if (end.hasEnd && end.segmentCount > 0u) {
        const quint32 segCount = end.segmentCount;
        QString dirPrefix = dir.path();
        if (!dirPrefix.endsWith(QLatin1Char('/')) && !dirPrefix.endsWith(QLatin1Char('\\')))
            dirPrefix.append(QLatin1Char('/'));
        dirPrefix.append(QLatin1String("seg-00000000.bin"));
        const int digitPos = dirPrefix.size() - 12; // 8 digits before ".bin"
        auto makeSegPath = [&](quint32 idx) -> QString {
            QString p = dirPrefix;
            QChar *d = p.data() + digitPos;
            quint32 v = idx;
            for (int k = 7; k >= 0; --k) {
                d[k] = QLatin1Char(char('0' + (v % 10u)));
                v /= 10u;
            }
            return p;
        };

        if (segCount >= 16u) {
            const int workers = qBound(2, int(std::thread::hardware_concurrency()), 8);
            std::vector<QVector<SmbReplaySegment>> partial(static_cast<size_t>(workers));
            std::atomic_bool allOpened{true};
            std::atomic_bool anyGap{false};
            std::vector<std::thread> threads;
            threads.reserve(size_t(workers));
            for (int t = 0; t < workers; ++t) {
                const quint32 beginIdx = quint32((quint64(segCount) * quint64(t)) / quint64(workers));
                const quint32 endIdx   = quint32((quint64(segCount) * quint64(t + 1)) / quint64(workers));
                threads.emplace_back([&, t, beginIdx, endIdx]() {
                    QVector<SmbReplaySegment> local;
                    local.reserve(int(endIdx - beginIdx));
                    for (quint32 idx = beginIdx; idx < endIdx; ++idx) {
                        if ((cancel && cancel->load(std::memory_order_relaxed)) ||
                            !allOpened.load(std::memory_order_relaxed))
                            return;
                        SmbReplaySegment seg;
                        bool segGap = false;
                        if (!validateSegmentHeader(makeSegPath(idx), QString(), true, idx, seg, segGap)) {
                            allOpened.store(false, std::memory_order_relaxed);
                            return;
                        }
                        if (segGap) anyGap.store(true, std::memory_order_relaxed);
                        else local.append(std::move(seg));
                    }
                    partial[size_t(t)] = std::move(local);
                });
            }
            for (auto &th : threads) th.join();
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                recording.error = QStringLiteral("已取消");
                return recording;
            }
            if (allOpened.load(std::memory_order_relaxed)) {
                usedDirectSegs = true;
                if (anyGap.load(std::memory_order_relaxed)) gaps = true;
                int totalValid = 0;
                for (const auto &v : partial) totalValid += v.size();
                recording.segments.reserve(totalValid);
                for (auto &v : partial) {
                    for (auto &s : v) recording.segments.append(std::move(s));
                }
            } else {
                recording.segments.clear();
                gaps = !markerError.isEmpty();
            }
        } else {
            bool allOpened = true;
            recording.segments.reserve(int(segCount));
            for (quint32 idx = 0u; idx < segCount; ++idx) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    recording.error = QStringLiteral("已取消");
                    return recording;
                }
                SmbReplaySegment seg;
                bool segGap = false;
                if (!validateSegmentHeader(makeSegPath(idx), QString(), true, idx, seg, segGap)) {
                    allOpened = false;
                    break;
                }
                if (segGap) gaps = true;
                else recording.segments.append(std::move(seg));
            }
            if (allOpened) {
                usedDirectSegs = true;
            } else {
                recording.segments.clear();
                gaps = !markerError.isEmpty();
            }
        }
    }
    if (!usedDirectSegs) {
        const auto files = dir.entryList({QStringLiteral("seg-*.bin")}, QDir::Files);
        if (files.size() >= 16) {
            const int n = files.size();
            const int workers = qBound(2, int(std::thread::hardware_concurrency()), 8);
            std::vector<QVector<SmbReplaySegment>> partial(static_cast<size_t>(workers));
            std::atomic_bool anyGap{false};
            std::vector<std::thread> threads;
            threads.reserve(size_t(workers));
            for (int t = 0; t < workers; ++t) {
                const int b = (n * t) / workers;
                const int e = (n * (t + 1)) / workers;
                threads.emplace_back([&, t, b, e]() {
                    QVector<SmbReplaySegment> local;
                    local.reserve(e - b);
                    for (int i = b; i < e; ++i) {
                        if (cancel && cancel->load(std::memory_order_relaxed)) return;
                        SmbReplaySegment seg;
                        bool segGap = false;
                        const QString &entry = files.at(i);
                        if (!validateSegmentHeader(dir.filePath(entry), entry, false, 0u, seg, segGap) || segGap) {
                            anyGap.store(true, std::memory_order_relaxed);
                        } else {
                            local.append(std::move(seg));
                        }
                    }
                    partial[size_t(t)] = std::move(local);
                });
            }
            for (auto &th : threads) th.join();
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                recording.error = QStringLiteral("已取消");
                return recording;
            }
            if (anyGap.load(std::memory_order_relaxed)) gaps = true;
            int totalValid = 0;
            for (const auto &v : partial) totalValid += v.size();
            recording.segments.reserve(totalValid);
            for (auto &v : partial) {
                for (auto &s : v) recording.segments.append(std::move(s));
            }
        } else {
            recording.segments.reserve(files.size());
            for (const QString &entry : files) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    recording.error = QStringLiteral("已取消");
                    return recording;
                }
                SmbReplaySegment seg;
                bool segGap = false;
                if (!validateSegmentHeader(dir.filePath(entry), entry, false, 0u, seg, segGap)) {
                    gaps = true;
                } else if (segGap) {
                    gaps = true;
                } else {
                    recording.segments.append(std::move(seg));
                }
            }
        }
    }

    auto &segments = recording.segments;
    std::sort(segments.begin(), segments.end(), [](const SmbReplaySegment &a, const SmbReplaySegment &b) {
        return a.firstPoint != b.firstPoint ? a.firstPoint < b.firstPoint : a.index < b.index;
    });
    quint64 nextPoint = 0;
    quint64 nextIndex = 0;
    int valid = 0;
    for (int i = 0; i < segments.size(); ++i) {
        const auto &segment = segments[i];
        if (segment.firstPoint != nextPoint || segment.index != nextIndex) gaps = true;
        if (segment.firstPoint < nextPoint || segment.index < nextIndex) continue;
        nextPoint = segment.firstPoint + segment.pointCount;
        nextIndex = quint64(segment.index) + 1u;
        if (valid != i) segments[valid] = segment;
        ++valid;
    }
    segments.resize(valid);

    recording.totalPoints = end.hasEnd ? end.totalPoints : nextPoint;
    if (end.hasEnd && (quint32(segments.size()) != end.segmentCount || nextPoint != end.totalPoints ||
                       (end.status == 0 && info.finite && end.totalPoints != info.configuredPoints)))
        gaps = true;
    recording.complete = end.hasEnd && end.status == 0 && !gaps;
    if (gaps) recording.warning = QStringLiteral("段号、点号或文件头异常，缺失区间留空");
    else if (!end.hasEnd) recording.warning = QStringLiteral("尚无 record.end，只显示已发布的分段");
    else if (end.status != 0) recording.warning = QStringLiteral("记录未正常结束，状态 %1").arg(end.status);
    if (segments.isEmpty()) {
        if (end.hasEnd && end.segmentCount == 0)
            recording.error = end.status == 0 ? QStringLiteral("记录结束时没有采样点")
                                               : QStringLiteral("采集未完成，未保存样点（状态 %1）").arg(end.status);
        else if (end.hasEnd)
            recording.error = QStringLiteral("记录应有 %1 段，当前目录下没有可读的波形分段").arg(end.segmentCount);
        else
            recording.error = QStringLiteral("还没有已发布的波形分段");
    }
    return recording;
}

static SmbReplayWindow readExactWindow(const SmbReplayRecording &record, quint64 firstPoint,
                                       quint64 endPoint, quint32 visibleMask, bool validateTail,
                                       const std::atomic_bool *cancel)
{
    SmbReplayWindow result;
    const auto &info = record.info;
    const auto &segments = record.segments;
    const auto firstSegment = std::lower_bound(segments.cbegin(), segments.cend(), firstPoint,
        [](const SmbReplaySegment &segment, quint64 point) {
            return segment.firstPoint + segment.pointCount <= point;
        });
    for (auto it = firstSegment; it != segments.cend() && it->firstPoint < endPoint; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            return result;
        }
        const quint64 begin = qMax(firstPoint, it->firstPoint);
        const quint64 finish = qMin(endPoint, it->firstPoint + it->pointCount);
        SmbReplaySpan span{begin, finish - begin, 1u, {}};
        bool cancelled = false;
        QString problem;
        if (!validateTail && record.overviewCache) {
            problem = readSamplesIndexed(record, *it, quint32(begin - it->firstPoint),
                                         quint32(finish - it->firstPoint), visibleMask,
                                         span.channels, cancel, &cancelled);
        } else {
            RecordFile file(it->filePath);
            SegmentHeader header{};
            if (!file.open(QIODevice::ReadOnly)) problem = file.errorString();
            else problem = readSegmentHeader(file, header);
            if (problem.isEmpty() &&
                (header.recordId != info.recordId || header.index != it->index ||
                 header.firstPoint != it->firstPoint || header.pointCount != it->pointCount ||
                 header.channelMask != info.channelMask || header.sampleRate != info.sampleRate))
                problem = QStringLiteral("文件头发生变化");
            if (problem.isEmpty()) {
                problem = readSamples(file, header, quint32(begin - it->firstPoint),
                                      quint32(finish - it->firstPoint), visibleMask,
                                      span.channels, validateTail, cancel, &cancelled);
            }
        }
        if (cancelled) {
            result.cancelled = true;
            return result;
        }
        if (problem.isEmpty()) result.spans.append(std::move(span));
        else if (result.warning.isEmpty())
            result.warning = QStringLiteral("第 %1 段读取失败：%2").arg(it->index).arg(problem);
    }
    return result;
}

SmbReplayWindow readSmbReplayWindow(const SmbReplayRecording &record, quint64 firstPoint,
                                    quint64 endPoint, quint32 visibleMask,
                                    int targetBuckets, const std::atomic_bool *cancel,
                                    int maxUncachedBudgetSegments)
{
    notifyInteractiveReplayIoActivity();
    SmbReplayWindow result;
    if (endPoint <= firstPoint) return result;
    const quint64 spanPts = endPoint - firstPoint;

    if (targetBuckets <= 0) {
        if (spanPts > SmbReplayMaxWindowPoints) {
            result.warning = QStringLiteral("回放视窗点数超出读取范围");
            return result;
        }
        return readExactWindow(record, firstPoint, endPoint, visibleMask, true, cancel);
    }

    const quint64 effTarget = quint64(qBound(64, targetBuckets, 8192));
    if (spanPts <= qMax<quint64>(effTarget * 4ULL, 8192ULL)) {
        return readExactWindow(record, firstPoint, endPoint, visibleMask, false, cancel);
    }

    const quint64 desiredBucket = (spanPts + effTarget - 1ULL) / effTarget;
    const auto &info = record.info;
    const auto &segments = record.segments;
    const auto firstSegment = std::lower_bound(segments.cbegin(), segments.cend(), firstPoint,
        [](const SmbReplaySegment &segment, quint64 point) {
            return segment.firstPoint + segment.pointCount <= point;
        });

    if (desiredBucket < SmbOverviewBucketPoints / 2u) {
        const quint32 bucketPts = qMax<quint32>(2u, quint32(desiredBucket));
        const quint32 wantMask = visibleMask & info.channelMask;
        for (auto it = firstSegment; it != segments.cend() && it->firstPoint < endPoint; ++it) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                result.cancelled = true;
                return result;
            }
            const quint64 begin = qMax(firstPoint, it->firstPoint);
            const quint64 finish = qMin(endPoint, it->firstPoint + it->pointCount);
            if (finish <= begin) continue;

            SmbReplaySpan span;
            bool cancelled = false;
            const QString problem = readMidZoomSpanIndexed(
                record, *it, quint32(begin - it->firstPoint), quint32(finish - it->firstPoint),
                wantMask, bucketPts, span, cancel, &cancelled);
            if (cancelled) {
                result.cancelled = true;
                return result;
            }
            if (!problem.isEmpty()) {
                if (result.warning.isEmpty())
                    result.warning = QStringLiteral("第 %1 段读取失败：%2").arg(it->index).arg(problem);
                continue;
            }
            result.spans.append(std::move(span));
        }
        return result;
    }

    const quint64 rawOutBucket = qMax<quint64>(SmbOverviewBucketPoints,
        ((desiredBucket + SmbOverviewBucketPoints - 1ULL) / SmbOverviewBucketPoints) * SmbOverviewBucketPoints);
    const quint32 outBucketPts = quint32(qMin<quint64>(rawOutBucket, quint64(1u << 28)));
    const quint32 mult = qMax<quint32>(1u, outBucketPts / SmbOverviewBucketPoints);
    const quint32 wantMask = visibleMask & info.channelMask;
    int uncachedBuilt = 0;

    for (auto it = firstSegment; it != segments.cend() && it->firstPoint < endPoint; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            return result;
        }
        std::shared_ptr<const SegmentOverview> ovwPtr;
        QString problem;
        bool cancelled = false;
        if (!acquireSegmentOverview(record, *it, cancel, &cancelled,
                                    uncachedBuilt, maxUncachedBudgetSegments, ovwPtr, problem) || !ovwPtr) {
            if (cancelled) {
                result.cancelled = true;
                return result;
            }
            if (result.warning.isEmpty() && !problem.isEmpty())
                result.warning = QStringLiteral("第 %1 段概览读取失败：%2").arg(it->index).arg(problem);
            continue;
        }
        const SegmentOverview &ovw = *ovwPtr;
        ++result.totalSegments;
        if (ovw.isProbe) result.incompleteOverview = true;
        else ++result.cachedSegments;

        const quint64 segBegin = qMax(firstPoint, it->firstPoint) - it->firstPoint;
        const quint64 segEnd = qMin(endPoint, it->firstPoint + it->pointCount) - it->firstPoint;
        if (segEnd <= segBegin) continue;

        const quint32 rawLoB = quint32(segBegin / SmbOverviewBucketPoints);
        const quint32 rawHiB = quint32((segEnd + SmbOverviewBucketPoints - 1ULL) / SmbOverviewBucketPoints);
        const quint32 bLo = (rawLoB / mult) * mult;
        const quint32 bHi = qMin(ovw.bucketCount, ((rawHiB + mult - 1u) / mult) * mult);
        if (bLo >= bHi) continue;

        const quint32 outBuckets = (bHi - bLo + mult - 1u) / mult;
        const quint64 spanFirst = it->firstPoint + quint64(bLo) * SmbOverviewBucketPoints;
        const quint64 spanLimitEnd = qMin(it->firstPoint + it->pointCount,
                                          it->firstPoint + quint64(bHi) * SmbOverviewBucketPoints);
        SmbReplaySpan span;
        span.firstPoint = spanFirst;
        span.pointCount = spanLimitEnd - spanFirst;
        span.bucketPoints = outBucketPts;
        span.channels.resize(WD6522_CHANNEL_COUNT);

        const quint32 activeMask = wantMask & ovw.channelMask;
        const bool canUseL2 = ((mult % kOvwL2Ratio) == 0u) && (ovw.bucketCountL2 > 0u) &&
                              (ovw.channelsL2.size() == WD6522_CHANNEL_COUNT);
        const quint32 l2Mult = canUseL2 ? (mult / kOvwL2Ratio) : 0u;
        const quint32 bLoL2 = bLo / kOvwL2Ratio;
        const quint32 bHiL2 = qMin(ovw.bucketCountL2, (bHi + kOvwL2Ratio - 1u) / kOvwL2Ratio);

        for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
            if (!(activeMask & (1u << ch))) continue;
            if (canUseL2) {
                const auto &srcL2 = ovw.channelsL2.at(ch);
                if (srcL2.size() >= int(bHiL2 * 2u)) {
                    QVector<qint16> pairs(int(outBuckets * 2u));
                    const qint16 *sPtr = srcL2.constData();
                    qint16 *dPtr = pairs.data();
                    if (l2Mult == 1u) {
                        std::memcpy(dPtr, sPtr + bLoL2 * 2u, size_t(outBuckets) * 4);
                    } else {
                        for (quint32 ob = 0; ob < outBuckets; ++ob) {
                            const quint32 srcStart = bLoL2 + ob * l2Mult;
                            const quint32 srcEnd = qMin(bHiL2, srcStart + l2Mult);
                            qint16 mn = sPtr[srcStart * 2u];
                            qint16 mx = sPtr[srcStart * 2u + 1u];
                            for (quint32 b = srcStart + 1u; b < srcEnd; ++b) {
                                const qint16 loV = sPtr[b * 2u];
                                const qint16 hiV = sPtr[b * 2u + 1u];
                                if (loV < mn) mn = loV;
                                if (hiV > mx) mx = hiV;
                            }
                            dPtr[ob * 2u] = mn;
                            dPtr[ob * 2u + 1u] = mx;
                        }
                    }
                    span.channels[ch] = std::move(pairs);
                    continue;
                }
            }
            const auto &src = ovw.channels.at(ch);
            if (src.size() < int(bHi * 2)) continue;
            QVector<qint16> pairs(int(outBuckets * 2));
            const qint16 *sPtr = src.constData();
            qint16 *dPtr = pairs.data();
            if (mult == 1u) {
                std::memcpy(dPtr, sPtr + bLo * 2u, size_t(outBuckets) * 4);
            } else {
                for (quint32 ob = 0; ob < outBuckets; ++ob) {
                    const quint32 srcStart = bLo + ob * mult;
                    const quint32 srcEnd = qMin(bHi, srcStart + mult);
                    qint16 mn = sPtr[srcStart * 2];
                    qint16 mx = sPtr[srcStart * 2 + 1];
                    for (quint32 b = srcStart + 1u; b < srcEnd; ++b) {
                        const qint16 loV = sPtr[b * 2];
                        const qint16 hiV = sPtr[b * 2 + 1];
                        if (loV < mn) mn = loV;
                        if (hiV > mx) mx = hiV;
                    }
                    dPtr[ob * 2] = mn;
                    dPtr[ob * 2 + 1] = mx;
                }
            }
            span.channels[ch] = std::move(pairs);
        }
        result.spans.append(std::move(span));
    }
    return result;
}

static quint64 replayFreqProbeCap(double sampleRate)
{
    // 高采样率下按 10 ms 连续片段自适应放大频率探针点数（上限 SmbReplayMaxWindowPoints = 1M 点，125 MHz 约 8.39 ms），
    // 低采样率维持 100,000 点下限，避免 50~125 MHz 下低频信号无法检出两个周期。
    constexpr quint64 kMinProbe = 100000ULL;
    constexpr quint64 kMaxProbe = quint64(SmbReplayMaxWindowPoints);
    if (!(sampleRate > 0.0) || !std::isfinite(sampleRate)) return kMinProbe;
    const double want = std::round(sampleRate * 0.01);
    if (!(want > double(kMinProbe))) return kMinProbe;
    if (want >= double(kMaxProbe)) return kMaxProbe;
    return quint64(want);
}

QVector<SmbChannelMeasurement> measureSmbRange(const SmbReplayRecording &record,
    quint64 first, quint64 end, quint32 mask, const std::atomic_bool *cancel)
{
    QVector<SmbChannelMeasurement> result(WD6522_CHANNEL_COUNT);
    const quint32 wantMask = mask & record.info.channelMask;
    if (!wantMask || end <= first) return result;

    const quint64 freqProbeCap = replayFreqProbeCap(record.info.sampleRate);
    const quint64 spanLen = end - first;
    if (spanLen <= SmbReplayMaxWindowPoints) {
        const int probeLimit = int(qMin<quint64>(freqProbeCap, quint64(SmbReplayMaxWindowPoints)));
        QVector<QVector<qint16>> candidates(WD6522_CHANNEL_COUNT);
        QVector<QVector<qint16>> current(WD6522_CHANNEL_COUNT);
        quint64 previousEnd = 0;
        const auto window = readExactWindow(record, first, end, wantMask, false, cancel);
        if (window.cancelled || (cancel && cancel->load(std::memory_order_relaxed))) return {};
        for (const auto &span : window.spans) {
            for (int ch = 0; ch < result.size(); ++ch) {
                if (!(wantMask & (1u << ch))) continue;
                const auto &samples = span.channels.at(ch);
                auto &data = result[ch];
                if (samples.isEmpty()) continue;
                if (!data.points) data.minimum = data.maximum = samples.first();
                if (previousEnd != span.firstPoint) {
                    if (current[ch].size() > candidates[ch].size()) candidates[ch] = std::move(current[ch]);
                    current[ch].clear();
                }
                if (current[ch].size() < probeLimit)
                    current[ch] += samples.mid(0, probeLimit - current[ch].size());
                qint16 mn = 0, mx = 0;
                qint64 sSum = 0;
                quint64 sSumSq = 0;
                ScopeSimd::minMaxSumSumSqI16(samples.constData(), samples.size(), mn, mx, sSum, sSumSq);
                if (!data.points) {
                    data.minimum = mn;
                    data.maximum = mx;
                } else {
                    if (mn < data.minimum) data.minimum = mn;
                    if (mx > data.maximum) data.maximum = mx;
                }
                data.sum += sSum;
                data.sumSquares += sSumSq;
                data.points += quint64(samples.size());
                data.statPoints = data.points;
            }
            previousEnd = span.firstPoint + span.pointCount;
        }
        for (int ch = 0; ch < result.size(); ++ch) {
            const auto &probe = current[ch].size() > candidates[ch].size() ? current[ch] : candidates[ch];
            result[ch].frequency = WaveformModel::estimateFrequencyHz(probe, record.info.sampleRate);
        }
        return result;
    }

    auto foldRawWindowMinMax = [&](quint64 subFirst, quint64 subEnd) -> bool {
        if (subEnd <= subFirst) return true;
        const auto w = readExactWindow(record, subFirst, subEnd, wantMask, false, cancel);
        if (w.cancelled || (cancel && cancel->load(std::memory_order_relaxed))) return false;
        for (const auto &span : w.spans) {
            for (int ch = 0; ch < result.size(); ++ch) {
                if (!(wantMask & (1u << ch))) continue;
                const auto &samples = span.channels.at(ch);
                if (samples.isEmpty()) continue;
                auto &data = result[ch];
                qint16 mn = 0, mx = 0;
                ScopeSimd::minMaxI16(samples.constData(), samples.size(), mn, mx);
                if (!data.points) {
                    data.minimum = mn;
                    data.maximum = mx;
                } else {
                    if (mn < data.minimum) data.minimum = mn;
                    if (mx > data.maximum) data.maximum = mx;
                }
                data.points += quint64(samples.size());
            }
        }
        return true;
    };

    // 大跨度区间：利用 .ovw 极值索引毫秒级算出精确全局 min/max，再用分层连续切片统计均值/RMS/频率
    const auto &segments = record.segments;
    const auto firstSegment = std::lower_bound(segments.cbegin(), segments.cend(), first,
        [](const SmbReplaySegment &segment, quint64 point) {
            return segment.firstPoint + segment.pointCount <= point;
        });

    int uncachedBuilt = 0;
    for (auto it = firstSegment; it != segments.cend() && it->firstPoint < end; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return {};
        const quint64 segGlobalBegin = qMax(first, it->firstPoint);
        const quint64 segGlobalEnd = qMin(end, it->firstPoint + it->pointCount);
        if (segGlobalEnd <= segGlobalBegin) continue;

        std::shared_ptr<const SegmentOverview> ovwPtr;
        QString problem;
        bool cancelled = false;
        const bool gotOvw = acquireSegmentOverview(record, *it, cancel, &cancelled,
                                                   uncachedBuilt, 0, ovwPtr, problem) && ovwPtr;
        if (cancelled || (cancel && cancel->load(std::memory_order_relaxed))) return {};

        if (!gotOvw || ovwPtr->isProbe) {
            if (!foldRawWindowMinMax(segGlobalBegin, segGlobalEnd)) return {};
            continue;
        }
        const SegmentOverview &ovw = *ovwPtr;

        const quint64 segBegin = segGlobalBegin - it->firstPoint;
        const quint64 segEnd = segGlobalEnd - it->firstPoint;
        const quint32 bFullStart = quint32((segBegin + SmbOverviewBucketPoints - 1ULL) / SmbOverviewBucketPoints);
        const quint32 bFullEnd = (segEnd >= it->pointCount)
            ? ovw.bucketCount
            : qMin(ovw.bucketCount, quint32(segEnd / SmbOverviewBucketPoints));

        if (bFullStart >= bFullEnd) {
            if (!foldRawWindowMinMax(segGlobalBegin, segGlobalEnd)) return {};
            continue;
        }

        const quint64 headEnd = it->firstPoint + quint64(bFullStart) * SmbOverviewBucketPoints;
        if (segGlobalBegin < headEnd && !foldRawWindowMinMax(segGlobalBegin, qMin(segGlobalEnd, headEnd)))
            return {};

        const quint64 midPoints = quint64(bFullEnd) * SmbOverviewBucketPoints >= quint64(bFullStart) * SmbOverviewBucketPoints
            ? qMin(segEnd, (bFullEnd >= ovw.bucketCount ? quint64(it->pointCount) : quint64(bFullEnd) * SmbOverviewBucketPoints))
              - quint64(bFullStart) * SmbOverviewBucketPoints
            : 0ULL;

        const quint32 activeMask = wantMask & ovw.channelMask;
        for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
            if (!(activeMask & (1u << ch))) continue;
            const auto &src = ovw.channels.at(ch);
            if (src.size() < int(bFullEnd * 2u)) continue;
            const qint16 *sPtr = src.constData();
            auto &data = result[ch];
            if (!data.points) {
                data.minimum = sPtr[bFullStart * 2u];
                data.maximum = sPtr[bFullStart * 2u + 1u];
            }
            for (quint32 b = bFullStart; b < bFullEnd; ++b) {
                const qint16 mn = sPtr[b * 2u];
                const qint16 mx = sPtr[b * 2u + 1u];
                if (mn < data.minimum) data.minimum = mn;
                if (mx > data.maximum) data.maximum = mx;
            }
            data.points += midPoints;
        }

        if (bFullEnd < ovw.bucketCount) {
            const quint64 tailBegin = it->firstPoint + quint64(bFullEnd) * SmbOverviewBucketPoints;
            if (tailBegin < segGlobalEnd && !foldRawWindowMinMax(tailBegin, segGlobalEnd))
                return {};
        }
    }

    // 分层均匀切片统计 Sum / SumSq 与连续片段频率估计
    constexpr quint64 kSliceCount = 16;
    constexpr quint64 kStatSlicePts = 16384;
    const quint64 freqSlicePts = qMax<quint64>(65536ULL, freqProbeCap);
    constexpr quint64 kMidSlice = kSliceCount / 2;

    QVector<QVector<qint16>> freqProbe(WD6522_CHANNEL_COUNT);
    quint64 nextAllowed = first;
    for (quint64 s = 0; s < kSliceCount; ++s) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return {};
        const quint64 slicePts = qMin(spanLen, (s == kMidSlice) ? freqSlicePts : kStatSlicePts);
        const quint64 rawStart = first + ((spanLen > slicePts && kSliceCount > 1)
            ? (s * (spanLen - slicePts)) / (kSliceCount - 1) : 0ULL);
        const quint64 sliceStart = qMax(nextAllowed, rawStart);
        const quint64 sliceEnd = qMin(end, sliceStart + slicePts);
        if (sliceEnd <= sliceStart) continue;
        nextAllowed = sliceEnd;

        const auto w = readExactWindow(record, sliceStart, sliceEnd, wantMask, false, cancel);
        if (w.cancelled || (cancel && cancel->load(std::memory_order_relaxed))) return {};
        for (const auto &span : w.spans) {
            for (int ch = 0; ch < result.size(); ++ch) {
                if (!(wantMask & (1u << ch))) continue;
                const auto &samples = span.channels.at(ch);
                if (samples.isEmpty()) continue;
                auto &data = result[ch];
                qint16 mn = 0, mx = 0;
                qint64 sSum = 0;
                quint64 sSumSq = 0;
                ScopeSimd::minMaxSumSumSqI16(samples.constData(), samples.size(), mn, mx, sSum, sSumSq);
                if (data.points == 0 && data.statPoints == 0) {
                    data.minimum = mn;
                    data.maximum = mx;
                } else {
                    if (mn < data.minimum) data.minimum = mn;
                    if (mx > data.maximum) data.maximum = mx;
                }
                data.sum += sSum;
                data.sumSquares += sSumSq;
                data.statPoints += quint64(samples.size());
                data.overviewFast = true;
                if (s == kMidSlice || freqProbe[ch].isEmpty()) {
                    if (samples.size() > freqProbe[ch].size())
                        freqProbe[ch] = samples;
                }
            }
        }
    }

    for (int ch = 0; ch < result.size(); ++ch) {
        if (!freqProbe[ch].isEmpty())
            result[ch].frequency = WaveformModel::estimateFrequencyHz(freqProbe[ch], record.info.sampleRate);
    }
    return result;
}

QString exportSmbCapture(const SmbReplayRecording &record, const QString &path)
{
    const auto &info = record.info;
    if (!info.finite || !record.complete || !record.totalPoints || record.totalPoints > WD_RING_SAMPLES)
        return QStringLiteral("请选择完整的定长采集或触发轮次");
    return exportSmbRange(record, path, 0, record.totalPoints, info.channelMask);
}

QString exportSmbRange(const SmbReplayRecording &record, const QString &path,
                       quint64 first, quint64 end, quint32 mask)
{
    const auto &info = record.info;
    mask &= info.channelMask;
    if (!mask || end <= first || end > record.totalPoints || end - first > WD_RING_SAMPLES)
        return QStringLiteral("请选择通道和有效的时间区间（每路最多 1,048,576 点）");
    const auto pointCount = end - first;
    const auto window = readSmbReplayWindow(record, first, end, mask);
    if (!window.warning.isEmpty()) return window.warning;
    quint64 nextPoint = first;
    for (const auto &span : window.spans) {
        if (span.firstPoint != nextPoint) return QStringLiteral("本轮样点存在缺口");
        nextPoint += span.pointCount;
    }
    if (nextPoint != end) return QStringLiteral("所选区间样点不完整，无法连续导出");

    WdFileHdr header{};
    header.magic = WD_MAGIC_FILE;
    header.version = WD_FILE_VERSION;
    header.headerSize = WD_FILE_HDR_SIZE;
    header.chMask = mask;
    header.sampCount = quint32(pointCount);
    header.rsvd[0] = info.cardRange;
    if (info.finite && first <= quint64(std::numeric_limits<qint64>::max())) {
        const qint64 t0 = info.triggerPoint - qint64(first);
        if (t0 >= std::numeric_limits<qint32>::min() && t0 <= std::numeric_limits<qint32>::max())
            DataParser::writeWaveFileTrigger(header, {qint32(t0), info.channelTrigger,
                info.triggerLevelUv, info.triggerChannel, info.triggerEdge, record.triggerEvent});
    }
    quint64 offset = WD_FILE_HDR_SIZE;
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (!(mask & (1u << ch))) continue;
        header.chOffset[ch] = offset;
        header.sps[ch] = info.sampleRate;
        header.rangeVpp[ch] = VoltageConverter::nominalRangeForCode(info.rangeCodes[ch]);
        header.probe[ch] = 1.0;
        offset += pointCount * sizeof(qint16);
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return file.errorString();
    if (file.write(reinterpret_cast<const char *>(&header), sizeof(header)) != qint64(sizeof(header)))
        return file.errorString();
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (!(mask & (1u << ch))) continue;
        for (const auto &span : window.spans) {
            const auto &samples = span.channels.at(ch);
            const qint64 bytes = qint64(samples.size()) * sizeof(qint16);
            if (file.write(reinterpret_cast<const char *>(samples.constData()), bytes) != bytes)
                return file.errorString();
        }
    }
    return file.commit() ? QString() : file.errorString();
}


namespace {
constexpr char kCsvTwoDigits[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

inline void csvPut2(char *&p, unsigned v)
{
    const char *d = kCsvTwoDigits + v * 2u;
    p[0] = d[0];
    p[1] = d[1];
    p += 2;
}

inline void csvAppendUInt64(char *&p, quint64 v)
{
    char tmp[24];
    char *e = tmp + sizeof(tmp);
    char *q = e;
    while (v >= 100ULL) {
        const unsigned r = unsigned(v % 100ULL);
        v /= 100ULL;
        q -= 2;
        q[0] = kCsvTwoDigits[r * 2u];
        q[1] = kCsvTwoDigits[r * 2u + 1u];
    }
    if (v >= 10ULL) {
        const unsigned r = unsigned(v);
        q -= 2;
        q[0] = kCsvTwoDigits[r * 2u];
        q[1] = kCsvTwoDigits[r * 2u + 1u];
    } else {
        *--q = char('0' + v);
    }
    const size_t n = size_t(e - q);
    std::memcpy(p, q, n);
    p += n;
}

inline void csvAppendInt64(char *&p, qint64 v)
{
    if (v < 0) {
        *p++ = '-';
        csvAppendUInt64(p, quint64(0) - quint64(v));
    } else {
        csvAppendUInt64(p, quint64(v));
    }
}

inline void csvAppendFixed6(char *&p, double v)
{
    if (!std::isfinite(v) || std::fabs(v) >= 1e12) {
        const int n = std::snprintf(p, 40, "%.6f", v);
        if (n > 0) p += n;
        return;
    }
    const bool neg = (v < 0.0);
    const double av = neg ? -v : v;
    const quint64 scaled = quint64(av * 1000000.0 + 0.5);
    if (neg && (scaled > 0ULL)) *p++ = '-';
    const quint64 ip = scaled / 1000000ULL;
    const unsigned fp = unsigned(scaled - ip * 1000000ULL);
    csvAppendUInt64(p, ip);
    *p++ = '.';
    const unsigned hi = fp / 10000u;
    const unsigned rem = fp - hi * 10000u;
    const unsigned mid = rem / 100u;
    const unsigned lo = rem - mid * 100u;
    csvPut2(p, hi);
    csvPut2(p, mid);
    csvPut2(p, lo);
}

inline void csvAppendDoubleG7(char *&p, double v)
{
    if (v == 0.0) {
        *p++ = '0';
        return;
    }
    const double av = std::fabs(v);
    if (!std::isfinite(av) || av < 1e-4 || av >= 9999999.5) {
        const int n = std::snprintf(p, 32, "%.7g", v);
        if (n > 0) p += n;
        return;
    }
    if (v < 0.0) *p++ = '-';
    int exp10 = 0;
    if (av >= 1.0) {
        if (av >= 1e3) {
            if (av >= 1e5) exp10 = (av >= 1e6) ? 6 : 5;
            else exp10 = (av >= 1e4) ? 4 : 3;
        } else {
            if (av >= 1e2) exp10 = 2;
            else if (av >= 1e1) exp10 = 1;
            else exp10 = 0;
        }
    } else {
        if (av >= 1e-2) exp10 = (av >= 1e-1) ? -1 : -2;
        else exp10 = (av >= 1e-3) ? -3 : -4;
    }
    static constexpr double kPow10D[11] = {
        1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10
    };
    static constexpr quint64 kPow10U[11] = {
        1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL,
        1000000ULL, 10000000ULL, 100000000ULL, 1000000000ULL, 10000000000ULL
    };
    int fracDigits = 6 - exp10; // [0..10]
    quint64 scaled = quint64(av * kPow10D[fracDigits] + 0.5);
    if (scaled >= 10000000ULL) {
        ++exp10;
        if (exp10 >= 7) {
            // Undo sign and let snprintf format scientific notation
            if (v < 0.0) --p;
            const int n = std::snprintf(p, 32, "%.7g", v);
            if (n > 0) p += n;
            return;
        }
        --fracDigits;
        scaled = 1000000ULL;
    }
    const quint64 powF = kPow10U[fracDigits];
    const quint64 ip = scaled / powF;
    quint64 fp = scaled - ip * powF;
    csvAppendUInt64(p, ip);
    if (fp > 0ULL) {
        *p++ = '.';
        char *fracStart = p;
        char *q = fracStart + fracDigits;
        int remDigits = fracDigits;
        while (remDigits >= 2) {
            const unsigned r = unsigned(fp % 100ULL);
            fp /= 100ULL;
            q -= 2;
            q[0] = kCsvTwoDigits[r * 2u];
            q[1] = kCsvTwoDigits[r * 2u + 1u];
            remDigits -= 2;
        }
        if (remDigits == 1) {
            *--q = char('0' + fp);
        }
        char *endPtr = fracStart + fracDigits;
        while (endPtr > fracStart && endPtr[-1] == '0') --endPtr;
        p = endPtr;
    }
}

struct CsvUtcSecCache {
    qint64 cachedSec = std::numeric_limits<qint64>::min();
    char prefix[24]{}; // "YYYY-MM-DDTHH:MM:SS."
    int prefixLen = 0;

    inline void appendIso(char *&p, qint64 utcNs)
    {
        const qint64 sec = floorDivI64(utcNs, 1000000000LL);
        const unsigned nanos = unsigned(utcNs - sec * 1000000000LL);
        if (sec != cachedSec) {
            cachedSec = sec;
            const qint64 days = floorDivI64(sec, 86400LL);
            const int rem = int(sec - days * 86400LL);
            int year = 1970;
            unsigned month = 1, day = 1;
            civilFromDays(days, year, month, day);
            const int hour = rem / 3600;
            const int minute = (rem % 3600) / 60;
            const int second = rem % 60;
            prefixLen = std::snprintf(prefix, sizeof(prefix), "%04d-%02u-%02uT%02d:%02d:%02d.",
                                      year, month, day, hour, minute, second);
        }
        std::memcpy(p, prefix, size_t(prefixLen));
        p += prefixLen;
        // 9-digit nanoseconds via 2-digit LUT
        const unsigned d8 = nanos / 100000000u;
        const unsigned r8 = nanos - d8 * 100000000u;
        const unsigned g1 = r8 / 1000000u;
        const unsigned r6 = r8 - g1 * 1000000u;
        const unsigned g2 = r6 / 10000u;
        const unsigned r4 = r6 - g2 * 10000u;
        const unsigned g3 = r4 / 100u;
        const unsigned g4 = r4 - g3 * 100u;
        *p++ = char('0' + d8);
        csvPut2(p, g1);
        csvPut2(p, g2);
        csvPut2(p, g3);
        csvPut2(p, g4);
        *p++ = 'Z';
    }
};
} // namespace

QString exportSmbRangeCsv(const SmbReplayRecording &record, const QString &path,
                          quint64 first, quint64 end, quint32 mask, bool includeAbsoluteTime)
{
    const auto &info = record.info;
    mask &= info.channelMask;
    if (!mask || end <= first || end > record.totalPoints || end - first > WD_RING_SAMPLES || !info.sampleRate)
        return QStringLiteral("请选择通道和有效的时间区间（每路最多 1,048,576 点）");
    const auto window = readSmbReplayWindow(record, first, end, mask);
    if (!window.warning.isEmpty()) return window.warning;

    quint64 nextPoint = first;
    for (const auto &span : window.spans) {
        if (span.firstPoint != nextPoint) return QStringLiteral("所选区间样点存在缺口");
        nextPoint += span.pointCount;
    }
    if (nextPoint != end) return QStringLiteral("所选区间样点不完整，无法连续导出");

    int chList[WD_MAX_CH];
    double chScales[WD_MAX_CH];
    double chOffsets[WD_MAX_CH];
    int chCount = 0;
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (!(mask & (1u << ch))) continue;
        chList[chCount] = ch;
        chScales[chCount] = info.channelScaleVPerLsb(ch);
        chOffsets[chCount] = info.channelOffsetV(ch);
        ++chCount;
    }
    const bool absolute = includeAbsoluteTime && record.hasAbsoluteTime();

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return file.errorString();

    QByteArray header;
    header.reserve(1024);
    header.append(QStringLiteral("# 加固型分布式存储示波器 CSV 导出\n").toUtf8());
    header.append(QStringLiteral("# 采样率_Hz: %1\n").arg(double(info.sampleRate), 0, 'f', 3).toUtf8());
    header.append(QStringLiteral("# 总点数: %1\n").arg(end - first).toUtf8());
    if (!info.timeSource.isEmpty() || record.hasAbsoluteTime()) {
        header.append(QStringLiteral("# Time_Source: %1\n")
            .arg(info.timeSource.isEmpty() ? QStringLiteral("unknown") : info.timeSource).toUtf8());
        if (record.hasAbsoluteTime())
            header.append(QStringLiteral("# Start_UTC_ISO: %1\n")
                .arg(formatUtcEpochNsIso(record.sampleIndexToUtcEpochNs(first))).toUtf8());
    }
    header.append("Time_ms");
    if (absolute) header.append(",Time_UTC_ISO,Epoch_TAI_ns");
    for (int c = 0; c < chCount; ++c) {
        QString colLabel = formatSmbChannelLabel(chList[c], info.channelNames[size_t(chList[c])]);
        colLabel.replace(QLatin1Char(','), QLatin1Char(' '))
                .replace(QLatin1Char('\r'), QLatin1Char(' '))
                .replace(QLatin1Char('\n'), QLatin1Char(' '));
        header.append(',');
        header.append(colLabel.toUtf8());
        header.append("(V)");
    }
    header.append('\n');
    if (file.write(header) != header.size()) return file.errorString();

    // 预分析绝对时间模式：避免每行两次 upper_bound + 两次 TAI/UTC 字符串比较
    const bool isTaiScale = (info.timeScale.compare(QLatin1String("TAI"), Qt::CaseInsensitive) == 0);
    const qint64 taiOffsetNs = qint64(info.taiMinusUtcS) * 1000000000LL;
    const double effRate = info.effectiveSampleRateHz();
    const bool rateOk = effRate > 0.0 && std::isfinite(effRate);

    enum class TimeFastMode { Fallback, LinearInt, Linear, Anchors };
    TimeFastMode timeMode = TimeFastMode::Fallback;
    double linRefPos = 0.0;
    qint64 linRefPosInt = 0;
    qint64 linRefEpoch = 0;
    qint64 nsPerSampleInt = 0;
    const long double invRateNs = rateOk ? (1000000000.0L / (long double)effRate) : 0.0L;
    int anchorK = 0;

    auto tryPromoteLinearInt = [&]() {
        if (timeMode == TimeFastMode::Linear && info.sampleRate > 0 &&
            effRate == double(info.sampleRate) && (1000000000ULL % quint64(info.sampleRate)) == 0ULL &&
            std::floor(linRefPos) == linRefPos) {
            nsPerSampleInt = qint64(1000000000ULL / quint64(info.sampleRate));
            linRefPosInt = qint64(linRefPos);
            timeMode = TimeFastMode::LinearInt;
        }
    };

    if (absolute) {
        if (info.triggerRun && record.roundMeta.valid && record.roundMeta.triggerEpochNs >= 0 && rateOk) {
            timeMode = TimeFastMode::Linear;
            linRefPos = double(record.roundMeta.triggerPoint);
            linRefEpoch = record.roundMeta.triggerEpochNs;
            tryPromoteLinearInt();
        } else if (!info.triggerRun && record.timeAnchors.size() >= 2) {
            timeMode = TimeFastMode::Anchors;
            const auto it = std::upper_bound(record.timeAnchors.cbegin(), record.timeAnchors.cend(), double(first),
                [](double pos, const SmbTimeAnchor &a) { return pos < double(a.sampleIndex); });
            anchorK = qBound(0, int(it - record.timeAnchors.cbegin()) - 1, int(record.timeAnchors.size()) - 2);
        } else if (!info.triggerRun && rateOk) {
            bool foundSeg = false;
            for (const auto &seg : record.segments) {
                if ((seg.flags & FRAME_SEGMENT_FLAG_TIME_VALID) && seg.firstPointEpochNs >= 0) {
                    timeMode = TimeFastMode::Linear;
                    linRefPos = double(seg.firstPoint);
                    linRefEpoch = seg.firstPointEpochNs;
                    foundSeg = true;
                    break;
                }
            }
            if (!foundSeg && info.startEpochNs >= 0) {
                timeMode = TimeFastMode::Linear;
                linRefPos = 0.0;
                linRefEpoch = info.startEpochNs;
            }
            tryPromoteLinearInt();
        }
    }

    constexpr size_t kBufSize = 2u * 1024u * 1024u;
    constexpr size_t kFlushMargin = 2048u;
    std::vector<char> outBuf(kBufSize);
    char *const bufBegin = outBuf.data();
    char *const bufFlushLimit = bufBegin + (kBufSize - kFlushMargin);
    char *p = bufBegin;

    auto flushBuf = [&]() -> bool {
        if (p == bufBegin) return true;
        const qint64 n = qint64(p - bufBegin);
        if (file.write(bufBegin, n) != n) return false;
        p = bufBegin;
        return true;
    };

    CsvUtcSecCache utcCache;
    const double dtMs = 1000.0 / double(info.sampleRate);
    const double t0 = info.finite ? double(info.triggerPoint) : 0.0;
    const int nAnchors = record.timeAnchors.size();
    const SmbTimeAnchor *anchorData = record.timeAnchors.constData();

    const qint16 *chPtrs[WD_MAX_CH];
    for (const auto &span : window.spans) {
        for (int c = 0; c < chCount; ++c)
            chPtrs[c] = span.channels.at(chList[c]).constData();

        const quint64 basePt = span.firstPoint;
        const quint64 nPts = span.pointCount;
        for (quint64 idx = 0; idx < nPts; ++idx) {
            if (p >= bufFlushLimit && !flushBuf()) return file.errorString();
            const quint64 point = basePt + idx;
            const double tMs = (double(point) - t0) * dtMs;
            csvAppendFixed6(p, tMs);

            if (absolute) {
                qint64 rawNs = 0;
                if (timeMode == TimeFastMode::LinearInt) {
                    rawNs = linRefEpoch + (qint64(point) - linRefPosInt) * nsPerSampleInt;
                } else if (timeMode == TimeFastMode::Linear) {
                    const long double dt = (long double)(double(point) - linRefPos) * invRateNs;
                    rawNs = linRefEpoch + qint64(llroundl(dt));
                } else if (timeMode == TimeFastMode::Anchors) {
                    while (anchorK + 2 < nAnchors && double(point) >= double(anchorData[anchorK + 1].sampleIndex))
                        ++anchorK;
                    const SmbTimeAnchor &a = anchorData[anchorK];
                    const SmbTimeAnchor &b = anchorData[anchorK + 1];
                    const long double num = (long double)(double(point) - double(a.sampleIndex)) *
                                            (long double)(b.epochNs - a.epochNs);
                    const long double den = (long double)(b.sampleIndex - a.sampleIndex);
                    rawNs = a.epochNs + qint64(llroundl(num / den));
                } else {
                    record.samplePosToRawEpochNs(double(point), rawNs);
                }
                const qint64 taiNs = isTaiScale ? rawNs : (rawNs + taiOffsetNs);
                const qint64 utcNs = isTaiScale ? (rawNs - taiOffsetNs) : rawNs;
                *p++ = ',';
                utcCache.appendIso(p, utcNs);
                *p++ = ',';
                csvAppendInt64(p, taiNs);
            }

            for (int c = 0; c < chCount; ++c) {
                *p++ = ',';
                csvAppendDoubleG7(p, double(chPtrs[c][idx]) * chScales[c] + chOffsets[c]);
            }
            *p++ = '\n';
        }
    }
    if (!flushBuf()) return file.errorString();
    return file.commit() ? QString() : file.errorString();
}

QString exportSmbRangeTdms(const SmbReplayRecording &record, const QString &path,
                           quint64 first, quint64 end, quint32 mask,
                           const std::atomic_bool *cancel,
                           const std::function<void(int percent, quint64 donePoints, quint64 totalPoints)> &progressCb)
{
    const auto &info = record.info;
    mask &= info.channelMask;
    if (!mask || end <= first || end > record.totalPoints)
        return QStringLiteral("请选择通道和有效的时间区间");

    TdmsFileMeta meta;
    meta.title = info.triggerRun
        ? QStringLiteral("WD6522 记录 %1 · 第 %2 轮").arg(info.recordId).arg(record.round)
        : QStringLiteral("WD6522 记录 %1").arg(info.recordId);
    meta.description = QStringLiteral("WD6522 Scope export");
    meta.author = QStringLiteral("WD6522 Scope");
    meta.deviceId = info.deviceId;
    meta.boardModel = info.boardModel.isEmpty() ? QStringLiteral("WD6522") : info.boardModel;
    meta.timeSource = info.timeSource;
    meta.syncUncertaintyNs = info.syncUncertaintyNs;
    meta.timeScale = QStringLiteral("UTC");
    meta.taiMinusUtcS = info.taiMinusUtcS;
    meta.extraProps.append(TdmsProperty::fromUInt64(QStringLiteral("record_id"), info.recordId));
    meta.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("round"), record.round));
    meta.extraProps.append(TdmsProperty::fromUInt64(QStringLiteral("first_point"), first));
    const bool trigInSlice = info.finite && info.triggerPoint >= qint64(first) && info.triggerPoint < qint64(end);
    const qint64 relTrigPoint = trigInSlice ? (info.triggerPoint - qint64(first)) : -1;
    if (trigInSlice) {
        meta.extraProps.append(TdmsProperty::fromInt64(QStringLiteral("trigger_point"), relTrigPoint));
        meta.extraProps.append(TdmsProperty::fromBool(QStringLiteral("trigger_channel_mode"), info.channelTrigger));
        if (info.triggerChannel >= 0)
            meta.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("trigger_channel"), info.triggerChannel));
        meta.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("trigger_edge"), quint32(info.triggerEdge)));
        meta.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("trigger_level_v"), double(info.triggerLevelUv) / 1000000.0));
    }

    const bool absolute = record.hasAbsoluteTime();
    qint64 startUtcNs = 0;
    if (absolute) startUtcNs = record.sampleIndexToUtcEpochNs(first);
    else if (info.startUtc.isValid()) startUtcNs = info.startUtc.toMSecsSinceEpoch() * 1000000LL;

    QVector<TdmsChannelDef> defs;
    QVector<int> chs;
    int chToOut[WD6522_CHANNEL_COUNT];
    std::fill(std::begin(chToOut), std::end(chToOut), -1);
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (!(mask & (1u << ch))) continue;
        TdmsChannelDef def;
        def.name = formatSmbChannelLabel(ch, info.channelNames[size_t(ch)]);
        def.sampleType = TdmsSampleType::Int16;
        def.sampleRateHz = info.effectiveSampleRateHz();
        def.startUtcEpochNs = startUtcNs;
        if (trigInSlice && def.sampleRateHz > 0.0)
            def.startOffsetSec = -double(relTrigPoint) / def.sampleRateHz;
        def.scaleVPerLsb = info.channelScaleVPerLsb(ch);
        def.offsetV = info.channelOffsetV(ch);
        def.applyNiLinearScale = true;
        def.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("channel_index"), ch));
        def.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("card_range"), quint32(info.cardRange)));
        const double nomRange = VoltageConverter::nominalRangeForCode(info.rangeCodes[size_t(ch)]);
        if (nomRange > 0.0)
            def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("range_vpp"), nomRange));
        if (!info.channelNames[size_t(ch)].trimmed().isEmpty())
            def.extraProps.append(TdmsProperty::fromString(QStringLiteral("channel_alias"), info.channelNames[size_t(ch)].trimmed()));
        if (!info.channelCoupling[size_t(ch)].isEmpty())
            def.extraProps.append(TdmsProperty::fromString(QStringLiteral("coupling"), info.channelCoupling[size_t(ch)]));
        if (info.channelImpedanceOhm[size_t(ch)] > 0)
            def.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("impedance_ohm"), info.channelImpedanceOhm[size_t(ch)]));
        chToOut[ch] = defs.size();
        defs.append(def);
        chs.append(ch);
    }

    TdmsWriter writer;
    QString err;
    if (!writer.open(path, meta, QStringLiteral("WD6522"), defs, &err))
        return err.isEmpty() ? QStringLiteral("无法创建 TDMS 文件") : err;

    // 按段顺序单次打开文件、按大块（2M 点）流式写出 TDMS，彻底消除段内 O(N²) 反复重开与扫尾！
    const quint64 totalPoints = end - first;
    const quint32 outChCount = quint32(chs.size());
    constexpr quint32 kFlushThresholdPts = 2u * 1024u * 1024u;
    QVector<QVector<qint16>> outBufs;
    outBufs.resize(int(outChCount));
    const quint32 reservePts = quint32(qMin<quint64>(totalPoints, kFlushThresholdPts));
    for (quint32 i = 0; i < outChCount; ++i)
        outBufs[int(i)].reserve(int(reservePts));
    quint32 bufferedPts = 0;
    quint64 donePoints = 0;
    int lastPct = -1;
    QElapsedTimer progClock;
    progClock.start();

    auto flushOutBuffers = [&]() -> QString {
        if (bufferedPts == 0) return {};
        QVector<const qint16 *> ptrs;
        ptrs.reserve(int(outChCount));
        for (quint32 i = 0; i < outChCount; ++i)
            ptrs.append(outBufs[int(i)].constData());
        QString writeErr;
        if (!writer.writeInt16Segment(ptrs, quint64(bufferedPts), &writeErr))
            return writeErr.isEmpty() ? QStringLiteral("TDMS 写入失败") : writeErr;
        donePoints += bufferedPts;
        for (quint32 i = 0; i < outChCount; ++i)
            outBufs[int(i)].resize(0);
        bufferedPts = 0;
        if (progressCb && totalPoints > 0) {
            const int pct = qBound(0, int((donePoints * 100ULL) / totalPoints), 99);
            if (pct != lastPct || progClock.elapsed() >= 80) {
                lastPct = pct;
                progClock.restart();
                progressCb(pct, donePoints, totalPoints);
            }
        }
        return {};
    };

    const auto &segments = record.segments;
    const auto firstSegment = std::lower_bound(segments.cbegin(), segments.cend(), first,
        [](const SmbReplaySegment &segment, quint64 point) {
            return segment.firstPoint + segment.pointCount <= point;
        });

    QByteArray rawBlk;
    quint64 nextPoint = first;
    for (auto it = firstSegment; it != segments.cend() && it->firstPoint < end; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            writer.cancel();
            return QStringLiteral("已取消");
        }
        const quint64 segBeginGlobal = qMax(first, it->firstPoint);
        const quint64 segEndGlobal = qMin(end, it->firstPoint + it->pointCount);
        if (segEndGlobal <= segBeginGlobal) continue;
        if (segBeginGlobal != nextPoint) {
            writer.cancel();
            return QStringLiteral("所选区间样点存在缺口，无法连续导出");
        }

        RecordFile file(it->filePath);
        SegmentHeader header{};
        QString problem;
        if (!file.open(QIODevice::ReadOnly)) problem = file.errorString();
        else problem = readSegmentHeader(file, header);
        if (problem.isEmpty() &&
            (header.recordId != info.recordId || header.index != it->index ||
             header.firstPoint != it->firstPoint || header.pointCount != it->pointCount ||
             header.channelMask != info.channelMask || header.sampleRate != info.sampleRate))
            problem = QStringLiteral("文件头发生变化");
        if (!problem.isEmpty()) {
            writer.cancel();
            return QStringLiteral("第 %1 段读取失败：%2").arg(it->index).arg(problem);
        }

        const quint32 localFirst = quint32(segBeginGlobal - it->firstPoint);
        const quint32 localEnd = quint32(segEndGlobal - it->firstPoint);
        const quint32 fileChCount = qPopulationCount(header.channelMask);
        const qint64 fileSize = file.size();
        qint64 expectedEndPos = header.headerLen;
        quint32 posInSeg = 0;
        char countBuf[4];

        while (posInSeg < header.pointCount && posInSeg < localEnd) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                writer.cancel();
                return QStringLiteral("已取消");
            }
            if (file.read(countBuf, 4) != 4) {
                writer.cancel();
                return QStringLiteral("第 %1 段读取失败：缺少数据块点数").arg(it->index);
            }
            const quint32 blkPts = qFromLittleEndian<quint32>(countBuf);
            const qint64 blkBytes = qint64(blkPts) * fileChCount * 2;
            if (!blkPts || blkPts > kMaxBlockPoints || blkPts > header.pointCount - posInSeg ||
                blkBytes > fileSize - file.pos()) {
                writer.cancel();
                return QStringLiteral("第 %1 段读取失败：数据块点数或长度错误").arg(it->index);
            }
            expectedEndPos += 4 + blkBytes;

            const quint32 bStart = qMax(localFirst, posInSeg);
            const quint32 bFinish = qMin(localEnd, posInSeg + blkPts);
            const bool needAdvance = (posInSeg + blkPts < localEnd) && (posInSeg + blkPts < header.pointCount);

            if (bStart < bFinish) {
                const quint32 slicePts = bFinish - bStart;
                if (bufferedPts > 0 && bufferedPts + slicePts > kFlushThresholdPts) {
                    const QString ferr = flushOutBuffers();
                    if (!ferr.isEmpty()) { writer.cancel(); return ferr; }
                }

                const qint64 blockDataPos = file.pos();
                if (outChCount * 2u < fileChCount && blkBytes >= 32768) {
                    const qint64 sliceBytes = qint64(slicePts) * 2;
                    if (rawBlk.size() < int(sliceBytes)) rawBlk.resize(int(sliceBytes));
                    quint32 slot = 0;
                    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                        const quint32 bit = 1u << ch;
                        if (!(header.channelMask & bit)) continue;
                        const int oi = chToOut[ch];
                        if (oi >= 0) {
                            const qint64 targetPos = blockDataPos +
                                (qint64(slot) * blkPts + qint64(bStart - posInSeg)) * 2;
                            if (file.pos() != targetPos && !file.seek(targetPos)) {
                                writer.cancel();
                                return QStringLiteral("第 %1 段读取失败：无法定位通道数据偏移").arg(it->index);
                            }
                            auto &dst = outBufs[oi];
                            const int oldSz = dst.size();
                            dst.resize(oldSz + int(slicePts));
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                            if (file.read(reinterpret_cast<char *>(dst.data() + oldSz), sliceBytes) != sliceBytes) {
                                writer.cancel();
                                return QStringLiteral("第 %1 段读取失败：通道数据块读取不完整").arg(it->index);
                            }
#else
                            if (file.read(rawBlk.data(), sliceBytes) != sliceBytes) {
                                writer.cancel();
                                return QStringLiteral("第 %1 段读取失败：通道数据块读取不完整").arg(it->index);
                            }
                            qFromLittleEndian<quint16>(rawBlk.constData(), int(slicePts), dst.data() + oldSz);
#endif
                        }
                        ++slot;
                    }
                    if (needAdvance && file.pos() != blockDataPos + blkBytes &&
                        !file.seek(blockDataPos + blkBytes)) {
                        writer.cancel();
                        return QStringLiteral("第 %1 段读取失败：无法定位下一数据块").arg(it->index);
                    }
                } else {
                    if (rawBlk.size() < int(blkBytes)) rawBlk.resize(int(blkBytes));
                    if (file.read(rawBlk.data(), blkBytes) != blkBytes) {
                        writer.cancel();
                        return QStringLiteral("第 %1 段读取失败：数据块读取不完整").arg(it->index);
                    }
                    quint32 slot = 0;
                    for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                        const quint32 bit = 1u << ch;
                        if (!(header.channelMask & bit)) continue;
                        const int oi = chToOut[ch];
                        if (oi >= 0) {
                            const qint64 byteOff = (qint64(slot) * blkPts + qint64(bStart - posInSeg)) * 2;
                            auto &dst = outBufs[oi];
                            const int oldSz = dst.size();
                            dst.resize(oldSz + int(slicePts));
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
                            std::memcpy(dst.data() + oldSz, rawBlk.constData() + byteOff, size_t(slicePts) * 2);
#else
                            qFromLittleEndian<quint16>(rawBlk.constData() + byteOff, int(slicePts), dst.data() + oldSz);
#endif
                        }
                        ++slot;
                    }
                }
                bufferedPts += slicePts;
                nextPoint += slicePts;

                if (bufferedPts >= kFlushThresholdPts) {
                    const QString ferr = flushOutBuffers();
                    if (!ferr.isEmpty()) { writer.cancel(); return ferr; }
                }
            } else if (needAdvance) {
                if (!file.seek(file.pos() + blkBytes)) {
                    writer.cancel();
                    return QStringLiteral("第 %1 段读取失败：无法定位数据块").arg(it->index);
                }
            }
            posInSeg += blkPts;
        }
        if (localEnd == header.pointCount && posInSeg >= header.pointCount && expectedEndPos != fileSize) {
            writer.cancel();
            return QStringLiteral("第 %1 段读取失败：分段尾部存在多余数据").arg(it->index);
        }
    }

    const QString ferr = flushOutBuffers();
    if (!ferr.isEmpty()) { writer.cancel(); return ferr; }
    if (nextPoint != end) {
        writer.cancel();
        return QStringLiteral("所选区间样点不完整，无法连续导出");
    }
    if (!writer.close(&err)) return err.isEmpty() ? QStringLiteral("TDMS 收尾失败") : err;
    if (progressCb) progressCb(100, totalPoints, totalPoints);
    return {};
}

SmbDownloadResult downloadSmbRecords(
    const QVector<SmbRecordInfo> &records,
    const QString &destinationRoot,
    const std::atomic_bool *cancel,
    const std::function<void(const SmbDownloadProgress &)> &onProgress)
{
    SmbDownloadResult result;
    const QString destClean = QDir::cleanPath(QDir::fromNativeSeparators(destinationRoot));
    result.destinationRoot = destinationRoot;
    if (records.isEmpty() || destClean.isEmpty()) return result;

    struct CopyItem {
        QString srcPath;
        QString dstPath;
        quint64 size = 0;
    };
    struct CopyJob {
        SmbRecordInfo info;
        QString destRecordDir;
        QStringList subdirs;
        QVector<CopyItem> files;
        QString preError;
    };

    QVector<CopyJob> jobs;
    jobs.reserve(records.size());
    quint64 totalBytes = 0;

    for (const SmbRecordInfo &info : records) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            return result;
        }
        CopyJob job;
        job.info = info;
        const QString srcClean = QDir::cleanPath(QDir::fromNativeSeparators(info.directory));
        job.destRecordDir = destClean + QLatin1Char('/') + QString::number(info.recordId);
        const QString dstClean = QDir::cleanPath(job.destRecordDir);
        if (srcClean.compare(dstClean, Qt::CaseInsensitive) == 0) {
            job.preError = QStringLiteral("记录 %1 的目标目录与源目录相同").arg(info.recordId);
            jobs.append(std::move(job));
            continue;
        }
        const QDir srcDir(srcClean);
        if (!srcDir.exists()) {
            job.preError = QStringLiteral("记录 %1 源目录不存在").arg(info.recordId);
            jobs.append(std::move(job));
            continue;
        }

        QDirIterator it(srcClean, QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::NoSymLinks,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                result.cancelled = true;
                return result;
            }
            it.next();
            const QFileInfo fi = it.fileInfo();
            const QString rel = srcDir.relativeFilePath(fi.absoluteFilePath());
            if (rel.startsWith(QLatin1String(".round.tmp")) || rel.endsWith(QLatin1String(".tmp")) ||
                rel.endsWith(QLatin1String(".part")))
                continue;
            if (fi.isDir()) {
                job.subdirs.append(dstClean + QLatin1Char('/') + rel);
            } else if (fi.isFile()) {
                const quint64 fSize = quint64(qMax<qint64>(0, fi.size()));
                job.files.append({fi.absoluteFilePath(), dstClean + QLatin1Char('/') + rel, fSize});
                totalBytes += fSize;
            }
        }
        jobs.append(std::move(job));
    }

    QByteArray buffer;
    buffer.resize(int(kDownloadChunkBytes));
    quint64 copiedBytes = 0;
    QElapsedTimer notifyTimer;
    notifyTimer.start();

    auto emitProgress = [&](int recIdx, quint64 recId, const QString &fileName, bool force) {
        if (!onProgress) return;
        if (!force && notifyTimer.elapsed() < 80) return;
        notifyTimer.restart();
        onProgress({recIdx, jobs.size(), recId, copiedBytes, totalBytes, fileName});
    };

    for (int idx = 0; idx < jobs.size(); ++idx) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            break;
        }
        const CopyJob &job = jobs.at(idx);
        if (!job.preError.isEmpty()) {
            ++result.failedCount;
            result.errors.append(job.preError);
            continue;
        }
        if (!QDir().mkpath(job.destRecordDir)) {
            ++result.failedCount;
            result.errors.append(QStringLiteral("记录 %1 无法创建目标目录").arg(job.info.recordId));
            continue;
        }
        bool dirOk = true;
        for (const QString &sub : job.subdirs) {
            if (!QDir().mkpath(sub)) {
                dirOk = false;
                break;
            }
        }
        if (!dirOk) {
            ++result.failedCount;
            result.errors.append(QStringLiteral("记录 %1 无法创建子目录").arg(job.info.recordId));
            continue;
        }

        bool jobOk = true;
        QString jobErr;
        for (const CopyItem &item : job.files) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                result.cancelled = true;
                jobOk = false;
                break;
            }
            const QString fileName = QFileInfo(item.srcPath).fileName();
            emitProgress(idx, job.info.recordId, fileName, true);

            QFile srcFile(item.srcPath);
            if (!srcFile.open(QIODevice::ReadOnly)) {
                jobOk = false;
                jobErr = QStringLiteral("记录 %1 读取 %2 失败：%3")
                    .arg(job.info.recordId).arg(fileName, srcFile.errorString());
                break;
            }
            const QString tmpPath = item.dstPath + QStringLiteral(".tmp");
            QFile::remove(tmpPath);
            QFile dstFile(tmpPath);
            if (!dstFile.open(QIODevice::WriteOnly)) {
                jobOk = false;
                jobErr = QStringLiteral("记录 %1 写入 %2 失败：%3")
                    .arg(job.info.recordId).arg(fileName, dstFile.errorString());
                break;
            }
            while (!srcFile.atEnd()) {
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    result.cancelled = true;
                    jobOk = false;
                    break;
                }
                const qint64 got = srcFile.read(buffer.data(), buffer.size());
                if (got < 0) {
                    jobOk = false;
                    jobErr = QStringLiteral("记录 %1 读取 %2 失败：%3")
                        .arg(job.info.recordId).arg(fileName, srcFile.errorString());
                    break;
                }
                if (got == 0) break;
                if (dstFile.write(buffer.constData(), got) != got) {
                    jobOk = false;
                    jobErr = QStringLiteral("记录 %1 写入 %2 失败：%3")
                        .arg(job.info.recordId).arg(fileName, dstFile.errorString());
                    break;
                }
                copiedBytes += quint64(got);
                emitProgress(idx, job.info.recordId, fileName, false);
            }
            dstFile.flush();
            dstFile.close();
            srcFile.close();

            if (!jobOk) {
                QFile::remove(tmpPath);
                break;
            }
            bool renamedOk = false;
#ifdef Q_OS_WIN
            const std::wstring srcW = QDir::toNativeSeparators(tmpPath).toStdWString();
            const std::wstring dstW = QDir::toNativeSeparators(item.dstPath).toStdWString();
            renamedOk = (MoveFileExW(srcW.c_str(), dstW.c_str(), MOVEFILE_REPLACE_EXISTING) != 0);
#else
            QFile::remove(item.dstPath);
            renamedOk = QFile::rename(tmpPath, item.dstPath);
#endif
            if (!renamedOk) {
                QFile::remove(tmpPath);
                jobOk = false;
                jobErr = QStringLiteral("记录 %1 落盘 %2 失败")
                    .arg(job.info.recordId).arg(fileName);
                break;
            }
        }

        if (result.cancelled) break;
        if (jobOk) {
            ++result.succeededCount;
            result.downloadedDirs.append(job.destRecordDir);
        } else {
            ++result.failedCount;
            if (!jobErr.isEmpty()) result.errors.append(jobErr);
        }
    }
    return result;
}

StandaloneSegmentData readStandaloneSegmentFile(const QString &filePath)
{
    StandaloneSegmentData result;
    RecordFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        result.error = QStringLiteral("无法打开分段文件：%1").arg(file.errorString());
        return result;
    }
    SegmentHeader header{};
    const QString hdrErr = readSegmentHeader(file, header);
    if (!hdrErr.isEmpty()) {
        result.error = hdrErr;
        return result;
    }
    quint32 take = header.pointCount;
    if (take > SmbReplayMaxWindowPoints) {
        take = SmbReplayMaxWindowPoints;
        result.truncated = true;
    }
    const QString readErr = readSamples(file, header, 0, take, header.channelMask,
                                        result.channels, !result.truncated);
    if (!readErr.isEmpty()) {
        result.error = readErr;
        return result;
    }
    result.sampleRate = header.sampleRate;
    result.channelMask = header.channelMask;
    result.pointCount = take;
    return result;
}

QString streamSmbRawSegments(
    const SmbReplayRecording &record,
    quint32 channelMask,
    const std::atomic_bool *cancel,
    const std::function<bool(quint64 firstPoint, const QVector<QVector<qint16>> &channels,
                             int segIdx, int segCount)> &onSegment)
{
    if (!onSegment || record.segments.isEmpty()) return {};
    const auto &info = record.info;
    const quint32 wanted = channelMask & info.channelMask;
    if (!wanted) return QStringLiteral("所选通道未在记录通道掩码内");

    const int segCount = record.segments.size();
    QVector<QVector<qint16>> channels;
    for (int i = 0; i < segCount; ++i) {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return QStringLiteral("已取消");
        const SmbReplaySegment &seg = record.segments.at(i);
        RecordFile file(seg.filePath);
        if (!file.open(QIODevice::ReadOnly))
            return QStringLiteral("无法打开分段 %1：%2").arg(seg.index).arg(file.errorString());
        SegmentHeader header{};
        const QString hdrErr = readSegmentHeader(file, header);
        if (!hdrErr.isEmpty())
            return QStringLiteral("分段 %1 文件头错误：%2").arg(seg.index).arg(hdrErr);
        if (header.recordId != info.recordId || header.index != seg.index ||
            header.firstPoint != seg.firstPoint || header.pointCount != seg.pointCount)
            return QStringLiteral("分段 %1 元数据不匹配").arg(seg.index);

        bool wasCancelled = false;
        const QString readErr = readSamples(file, header, 0, header.pointCount,
                                            wanted, channels, false, cancel, &wasCancelled);
        if (wasCancelled) return QStringLiteral("已取消");
        if (!readErr.isEmpty())
            return QStringLiteral("读取分段 %1 失败：%2").arg(seg.index).arg(readErr);
        if (!onSegment(seg.firstPoint, channels, i, segCount))
            break;
    }
    return {};
}

namespace {
QElapsedTimer s_interactiveIoEpoch;
std::atomic<qint64> s_lastInteractiveIoMs{-1000000LL};
std::atomic_bool s_interactiveIoInited{false};
} // namespace

void notifyInteractiveReplayIoActivity()
{
    if (!s_interactiveIoInited.load(std::memory_order_acquire)) {
        static QMutex s_initMu;
        QMutexLocker lk(&s_initMu);
        if (!s_interactiveIoInited.load(std::memory_order_relaxed)) {
            s_interactiveIoEpoch.start();
            s_interactiveIoInited.store(true, std::memory_order_release);
        }
    }
    s_lastInteractiveIoMs.store(s_interactiveIoEpoch.elapsed(), std::memory_order_relaxed);
}

qint64 msSinceLastInteractiveReplayIo()
{
    if (!s_interactiveIoInited.load(std::memory_order_acquire))
        return 1000000LL;
    const qint64 last = s_lastInteractiveIoMs.load(std::memory_order_relaxed);
    if (last < 0) return 1000000LL;
    return qMax<qint64>(0, s_interactiveIoEpoch.elapsed() - last);
}

bool readSegmentOverviewChannels(
    const SmbReplayRecording &record,
    const SmbReplaySegment &seg,
    quint32 wantedMask,
    quint32 &outBucketPoints,
    quint32 &outBucketCount,
    QVector<QVector<qint16>> &outMinMaxPairs)
{
    outBucketPoints = 0;
    outBucketCount = 0;
    const quint32 mask = wantedMask & record.info.channelMask;
    if (!mask || seg.pointCount == 0) return false;

    // 1. 先检查内存缓存（仅接受完整概览，不接受粗探测 isProbe）
    if (record.overviewCache) {
        std::shared_ptr<const SegmentOverview> cached;
        {
            QMutexLocker lk(&record.overviewCache->mutex);
            cached = record.overviewCache->getOverviewLocked(seg.index);
        }
        if (cached && !cached->isProbe && cached->bucketCount > 0 &&
            cached->pointCount == seg.pointCount &&
            (cached->channelMask & mask) == mask) {
            outBucketPoints = cached->bucketPoints;
            outBucketCount = cached->bucketCount;
            outMinMaxPairs.resize(WD6522_CHANNEL_COUNT);
            for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
                if (mask & (1u << ch))
                    outMinMaxPairs[int(ch)] = cached->channels.at(int(ch));
            }
            return true;
        }
    }

    auto tryReadOvwFile = [&](const QString &ovwPath) -> bool {
        if (ovwPath.isEmpty()) return false;
#ifdef Q_OS_WIN
        if (HttpRangeRecordClient::isHttp(ovwPath)) {
            SegmentOverview overview;
            if (!readOverviewFile(ovwPath, record.info.recordId, seg.index, seg.firstPoint,
                                  seg.pointCount, record.info.channelMask, overview)) return false;
            outBucketPoints = overview.bucketPoints;
            outBucketCount = overview.bucketCount;
            outMinMaxPairs.resize(WD6522_CHANNEL_COUNT);
            for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch)
                if (mask & (1u << ch)) outMinMaxPairs[ch] = overview.channels.at(ch);
            return true;
        }
        const QString native = QDir::toNativeSeparators(ovwPath);
        HANDLE h = CreateFileW(
            reinterpret_cast<const wchar_t *>(native.utf16()),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        struct HandleGuard { HANDLE h; ~HandleGuard() { CloseHandle(h); } } guard{h};
        LARGE_INTEGER liSize{};
        uchar p[kOverviewHeaderBytes]{};
        DWORD got = 0;
        if (!GetFileSizeEx(h, &liSize) || !ReadFile(h, p, kOverviewHeaderBytes, &got, nullptr) ||
            got != DWORD(kOverviewHeaderBytes))
            return false;
        const qint64 fileSize = qint64(liSize.QuadPart);
#else
        RecordFile file(ovwPath);
        if (!file.open(QIODevice::ReadOnly)) return false;
        uchar p[kOverviewHeaderBytes]{};
        if (file.read(reinterpret_cast<char *>(p), kOverviewHeaderBytes) != kOverviewHeaderBytes)
            return false;
        const qint64 fileSize = file.size();
#endif
        if (std::memcmp(p, "WDOV", 4) != 0) return false;
        const quint16 version = qFromLittleEndian<quint16>(p + 4);
        const quint16 hdrSize = qFromLittleEndian<quint16>(p + 6);
        const quint64 hdrRecId = qFromLittleEndian<quint64>(p + 8);
        const quint32 hdrIdx = qFromLittleEndian<quint32>(p + 16);
        const quint32 hdrMask = qFromLittleEndian<quint32>(p + 20);
        const quint64 hdrFirstPt = qFromLittleEndian<quint64>(p + 24);
        const quint32 hdrPts = qFromLittleEndian<quint32>(p + 32);
        const quint32 hdrBucketPts = qFromLittleEndian<quint32>(p + 36);
        const quint32 hdrBucketCnt = qFromLittleEndian<quint32>(p + 40);
        if (version != kOverviewVersion || hdrSize != kOverviewHeaderBytes ||
            hdrRecId != record.info.recordId || hdrIdx != seg.index ||
            hdrMask != record.info.channelMask || hdrFirstPt != seg.firstPoint ||
            hdrPts != seg.pointCount || hdrBucketPts == 0 || hdrBucketCnt == 0 ||
            hdrBucketCnt != (seg.pointCount + hdrBucketPts - 1u) / hdrBucketPts)
            return false;

        const quint32 chCount = qPopulationCount(hdrMask);
        const qint64 rowBytes = qint64(hdrBucketCnt) * 4LL;
        if (fileSize != qint64(kOverviewHeaderBytes) + qint64(chCount) * rowBytes)
            return false;

        outMinMaxPairs.resize(WD6522_CHANNEL_COUNT);
        quint32 slot = 0;
        for (quint32 ch = 0; ch < WD6522_CHANNEL_COUNT; ++ch) {
            const quint32 bit = 1u << ch;
            if (!(hdrMask & bit)) continue;
            if (mask & bit) {
                const qint64 rowOff = qint64(kOverviewHeaderBytes) + qint64(slot) * rowBytes;
                QVector<qint16> pairs(int(hdrBucketCnt * 2u));
#ifdef Q_OS_WIN
                LARGE_INTEGER liOff{};
                liOff.QuadPart = LONGLONG(rowOff);
                if (!SetFilePointerEx(h, liOff, nullptr, FILE_BEGIN))
                    return false;
                qint64 readDone = 0;
                char *dst = reinterpret_cast<char *>(pairs.data());
                while (readDone < rowBytes) {
                    DWORD nRead = 0;
                    const DWORD chunk = DWORD(qMin<qint64>(rowBytes - readDone, 16LL * 1024LL * 1024LL));
                    if (!ReadFile(h, dst + readDone, chunk, &nRead, nullptr) || nRead == 0)
                        return false;
                    readDone += qint64(nRead);
                }
#else
                if (!file.seek(rowOff) ||
                    file.read(reinterpret_cast<char *>(pairs.data()), rowBytes) != rowBytes)
                    return false;
#endif
                outMinMaxPairs[int(ch)] = std::move(pairs);
            }
            ++slot;
        }
        outBucketPoints = hdrBucketPts;
        outBucketCount = hdrBucketCnt;
        return true;
    };

    // 2. 优先同目录侧车 seg-NNNNNNNN.ovw（下位机自动生成，仅读 1~4 路所需行）
    if (tryReadOvwFile(overviewSidecarPath(seg.filePath)))
        return true;

    // 3. 回退查本机 ovw_cache
    const qint64 binSize = recordFileSize(seg.filePath);
    if (binSize > 0) {
        if (tryReadOvwFile(overviewDiskCachePath(seg, record.info, binSize)))
            return true;
    }
    return false;
}

namespace {

constexpr const char *kChannelNamesFileName = "channel_names.json";
QMutex s_channelNamesCacheMutex;
QString s_channelNamesCacheScope;
QHash<quint64, QByteArray> s_settingsChannelNamesCache;

void ensureChannelNamesCacheScopeLocked()
{
    const QString scope = QCoreApplication::organizationName() + QLatin1Char('|') +
                          QCoreApplication::applicationName();
    if (s_channelNamesCacheScope != scope) {
        s_channelNamesCacheScope = scope;
        s_settingsChannelNamesCache.clear();
    }
}

QString normalizeCustomChannelName(int ch, const QString &raw)
{
    const QString t = raw.trimmed();
    if (t.isEmpty()) return QString();
    if (t.compare(QStringLiteral("CH%1").arg(ch), Qt::CaseInsensitive) == 0)
        return QString();
    return t;
}

bool parseChannelNamesJson(const QByteArray &raw, std::array<QString, 32> &outNames)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return false;
    outNames.fill(QString());
    const QJsonValue chVal = doc.object().value(QStringLiteral("channels"));
    if (chVal.isObject()) {
        const QJsonObject obj = chVal.toObject();
        for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
            bool ok = false;
            const int ch = it.key().toInt(&ok);
            if (ok && ch >= 0 && ch < 32)
                outNames[size_t(ch)] = normalizeCustomChannelName(ch, it.value().toString());
        }
        return true;
    }
    if (chVal.isArray()) {
        const QJsonArray arr = chVal.toArray();
        for (int ch = 0; ch < qMin(32, arr.size()); ++ch)
            outNames[size_t(ch)] = normalizeCustomChannelName(ch, arr.at(ch).toString());
        return true;
    }
    return false;
}

} // namespace

QString formatSmbChannelLabel(int ch, const QString &rawName)
{
    const QString base = QStringLiteral("CH%1").arg(ch);
    const QString custom = normalizeCustomChannelName(ch, rawName);
    return custom.isEmpty() ? base : QStringLiteral("%1 · %2").arg(base, custom);
}

bool readSmbDirectoryChannelNames(const QString &directory, std::array<QString, 32> &outNames)
{
    outNames.fill(QString());
    if (directory.isEmpty()) return false;
    RecordFile file(RecordDir(directory).filePath(QLatin1String(kChannelNamesFileName)));
    if (!file.open(QIODevice::ReadOnly)) return false;
    return parseChannelNamesJson(file.read(256 * 1024), outNames);
}

void loadSmbRecordChannelNames(SmbRecordInfo &info)
{
    std::array<QString, 32> recordCustom{};
    for (int ch = 0; ch < 32; ++ch)
        recordCustom[size_t(ch)] = normalizeCustomChannelName(ch, info.channelNames[size_t(ch)]);

    std::array<QString, 32> sidecar{};
    if (readSmbDirectoryChannelNames(info.directory, sidecar)) {
        for (int ch = 0; ch < 32; ++ch) {
            info.channelNames[size_t(ch)] = !sidecar[size_t(ch)].isEmpty()
                ? sidecar[size_t(ch)]
                : recordCustom[size_t(ch)];
        }
        return;
    }

    if (info.recordId > 0) {
        QByteArray cachedRaw;
        {
            QMutexLocker lock(&s_channelNamesCacheMutex);
            ensureChannelNamesCacheScopeLocked();
            auto it = s_settingsChannelNamesCache.constFind(info.recordId);
            if (it != s_settingsChannelNamesCache.cend()) {
                cachedRaw = *it;
            } else {
                QSettings settings;
                cachedRaw = settings.value(QStringLiteral("replayChannelNames/%1").arg(info.recordId)).toByteArray();
                s_settingsChannelNamesCache.insert(info.recordId, cachedRaw);
            }
        }
        std::array<QString, 32> cached{};
        if (!cachedRaw.isEmpty() && parseChannelNamesJson(cachedRaw, cached)) {
            for (int ch = 0; ch < 32; ++ch) {
                info.channelNames[size_t(ch)] = !cached[size_t(ch)].isEmpty()
                    ? cached[size_t(ch)]
                    : recordCustom[size_t(ch)];
            }
            return;
        }
    }

    for (int ch = 0; ch < 32; ++ch)
        info.channelNames[size_t(ch)] = recordCustom[size_t(ch)];
}

bool saveSmbRecordChannelNames(const QString &recordDir, quint64 recordId,
                               const std::array<QString, 32> &names,
                               QString *errorOut, bool *savedToDirOut)
{
    if (errorOut) errorOut->clear();
    if (savedToDirOut) *savedToDirOut = false;

    QJsonObject channelsObj;
    bool hasAny = false;
    for (int ch = 0; ch < 32; ++ch) {
        const QString clean = normalizeCustomChannelName(ch, names[size_t(ch)]);
        if (!clean.isEmpty()) {
            channelsObj.insert(QString::number(ch), clean);
            hasAny = true;
        }
    }

    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    if (recordId > 0) root.insert(QStringLiteral("record_id"), QString::number(recordId));
    root.insert(QStringLiteral("channels"), channelsObj);
    const QByteArray prettyJson = QJsonDocument(root).toJson(QJsonDocument::Indented);
    const QByteArray compactJson = QJsonDocument(root).toJson(QJsonDocument::Compact);

    // 1. 本机缓存兜底（共享只读或临时脱机时也能还原）
    if (recordId > 0) {
        QMutexLocker lock(&s_channelNamesCacheMutex);
        ensureChannelNamesCacheScopeLocked();
        QSettings settings;
        const QString key = QStringLiteral("replayChannelNames/%1").arg(recordId);
        if (hasAny) {
            settings.setValue(key, compactJson);
            s_settingsChannelNamesCache.insert(recordId, compactJson);
        } else {
            settings.remove(key);
            s_settingsChannelNamesCache.insert(recordId, QByteArray());
        }
    }

    // 2. 写入记录目录 sidecar 文件（跨电脑回放、下载记录均可自动带走）
    bool savedToDir = false;
    QString dirErr;
    if (HttpRangeRecordClient::isHttp(recordDir)) {
        savedToDir = HttpRangeRecordClient(recordDirectory(recordDir, recordId))
            .putJson(QLatin1String(kChannelNamesFileName), prettyJson, &dirErr);
    } else if (!recordDir.isEmpty()) {
        const QDir dir(recordDir);
        if (dir.exists()) {
            const QString filePath = dir.filePath(QLatin1String(kChannelNamesFileName));
            if (!hasAny) {
                if (!QFile::exists(filePath) || QFile::remove(filePath)) {
                    savedToDir = true;
                } else {
                    dirErr = QStringLiteral("无法删除旧的 channel_names.json");
                }
            } else {
                QSaveFile sf(filePath);
                if (sf.open(QIODevice::WriteOnly) &&
                    sf.write(prettyJson) == prettyJson.size() &&
                    sf.commit()) {
                    savedToDir = true;
                } else {
                    sf.cancelWriting();
                    QFile fallback(filePath);
                    if (fallback.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                        fallback.write(prettyJson) == prettyJson.size()) {
                        fallback.flush();
                        fallback.close();
                        savedToDir = true;
                    } else {
                        dirErr = fallback.errorString().isEmpty() ? sf.errorString() : fallback.errorString();
                    }
                }
            }
        } else {
            dirErr = QStringLiteral("记录目录不存在或尚未挂载");
        }
    }

    if (savedToDirOut) *savedToDirOut = savedToDir;
    if (!savedToDir && errorOut) *errorOut = dirErr;
    return savedToDir || (recordId > 0);
}

ContinuityReport scanSmbRecordContinuity(
    const SmbReplayRecording &record,
    quint64 firstPoint,
    quint64 endPoint,
    quint32 channelMask,
    const ContinuityCheckOptions &options,
    const QVector<double> &probeFactors,
    const QVector<bool> &invertedFlags,
    const QVector<QString> &channelNames,
    const QVector<QString> &units,
    const std::atomic_bool *cancel,
    const std::function<void(int percent, quint64 donePoints, quint64 totalPoints)> &progressCb)
{
    ContinuityReport report;
    const auto &info = record.info;
    report.isSmbRecord = true;
    report.sourceName = record.round
        ? QStringLiteral("测试 %1 · 第 %2 次触发").arg(info.recordId).arg(record.round)
        : QStringLiteral("测试 %1 · %2").arg(info.recordId)
              .arg(info.finite ? QStringLiteral("触发采集") : QStringLiteral("连续采集"));
    report.nominalSampleRateHz = double(info.sampleRate);
    report.actualSampleRateHz = info.actualSampleRateHz;
    report.rateShortfall = info.hasEffectiveRateShortfall();
    report.fifoOverflows = info.fifoOverflows;
    report.ringStalls = info.ringStalls;
    report.hasAbsoluteTime = record.hasAbsoluteTime();

    if (info.sampleRate == 0 || record.totalPoints == 0 || record.segments.isEmpty()) {
        report.error = QStringLiteral("当前记录没有可供检测的采样数据");
        return report;
    }

    const quint64 clampedFirst = qMin(firstPoint, record.totalPoints);
    const quint64 clampedEnd = qMin(endPoint, record.totalPoints);
    report.rangeFirstPoint = clampedFirst;
    report.rangeEndPoint = clampedEnd;
    if (clampedEnd <= clampedFirst) {
        report.error = QStringLiteral("检测区间为空");
        return report;
    }

    const quint32 wantMask = (channelMask ? channelMask : info.channelMask) & info.channelMask;
    if (!wantMask) {
        report.error = QStringLiteral("所选通道不在当前记录的通道集合内");
        return report;
    }

    // 1. 结构与硬件完整性诊断
    if (report.rateShortfall) {
        const double nominal = double(info.sampleRate);
        const double actual = info.actualSampleRateHz;
        if (actual > 0.0 && nominal > 0.0) {
            const double deficitPct = qMax(0.0, (1.0 - actual / nominal) * 100.0);
            report.warnings.append(QStringLiteral(
                "实测有效采样率 %1 低于标称 %2（偏低 %3%），可能存在总线带宽上限或前端硬件丢点")
                .arg(ScopeDsp::formatSiValue(actual, QStringLiteral("Hz"), 4),
                     ScopeDsp::formatSiValue(nominal, QStringLiteral("Hz"), 4))
                .arg(deficitPct, 0, 'f', 1));
        } else {
            report.warnings.append(QStringLiteral("记录元数据标记有效采样率低于标称值（可能存在前端丢点）"));
        }
    }
    if (info.fifoOverflows > 0) {
        report.warnings.append(QStringLiteral("录盘期间硬件缓存溢出 %1 次，数据可能存在缺口")
                                   .arg(info.fifoOverflows));
    }
    if (info.ringStalls > 0) {
        report.warnings.append(QStringLiteral("录盘期间落盘环形缓冲阻塞 %1 次").arg(info.ringStalls));
    }
    if (!record.warning.isEmpty()) {
        report.warnings.append(record.warning);
    }

    const auto &segments = record.segments;
    const auto firstSegIt = std::lower_bound(segments.cbegin(), segments.cend(), clampedFirst,
        [](const SmbReplaySegment &seg, quint64 pt) {
            return seg.firstPoint + seg.pointCount <= pt;
        });

    bool hasPrevSeg = false;
    quint32 prevSegIdx = 0;
    quint64 prevSegEnd = 0;
    for (auto it = firstSegIt; it != segments.cend() && it->firstPoint < clampedEnd; ++it) {
        if (hasPrevSeg) {
            if (it->index != prevSegIdx + 1u || it->firstPoint != prevSegEnd) {
                report.segmentGapDetected = true;
            }
        }
        hasPrevSeg = true;
        prevSegIdx = it->index;
        prevSegEnd = it->firstPoint + it->pointCount;
    }
    if (report.segmentGapDetected) {
        report.warnings.append(QStringLiteral("检测到文件分段号或首点索引不连续（分段间存在缺失区间）"));
    }

    // 2. 初始化逐通道流式分析器
    struct ChanScanState {
        int ch = 0;
        double scale = 1.0;
        double offset = 0.0;
        ContinuityStreamAnalyzer analyzer;
    };
    QVector<ChanScanState> states;
    int chToState[WD6522_CHANNEL_COUNT];
    std::fill(std::begin(chToState), std::end(chToState), -1);

    const quint64 t0SampleIdx = info.finite ? quint64(qMax<qint64>(0, info.triggerPoint)) : 0ULL;
    const qint64 baseUtcNs = record.baseUtcEpochNsForT0();
    for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch) {
        if (!(wantMask & (1u << ch))) continue;
        ChanScanState st;
        st.ch = ch;
        const double probe = (ch < probeFactors.size() && probeFactors.at(ch) > 0.0)
                                 ? probeFactors.at(ch) : 1.0;
        const bool inv = (ch < invertedFlags.size()) ? invertedFlags.at(ch) : false;
        const double sign = inv ? -1.0 : 1.0;
        st.scale = info.channelScaleVPerLsb(ch) * probe * sign;
        st.offset = info.channelOffsetV(ch) * probe * sign;
        const QString chName = (ch < channelNames.size() && !channelNames.at(ch).isEmpty())
                                   ? channelNames.at(ch)
                                   : (!info.channelNames[size_t(ch)].isEmpty()
                                          ? info.channelNames[size_t(ch)]
                                          : QStringLiteral("CH%1").arg(ch));
        const QString unit = (ch < units.size() && !units.at(ch).isEmpty())
                                 ? units.at(ch) : QStringLiteral("V");
        const double chRangeV = VoltageConverter::nominalRangeForCode(info.rangeCodes[size_t(ch)]) * probe;
        st.analyzer.configure(ch, chName, unit, double(info.sampleRate), chRangeV, options,
                              0.0, baseUtcNs, t0SampleIdx);
        chToState[ch] = states.size();
        states.append(std::move(st));
    }

    const quint64 totalPointsToScan = clampedEnd - clampedFirst;
    const quint64 calMaxPts = quint64(qBound(1024, options.calibrationMaxSamples, 262144));
    const quint64 calEnd = qMin(clampedEnd, clampedFirst + calMaxPts);

    // 3. 阶段 1：采样前 calMaxPts 点进行自适应阈值校准（直接使用整型通道切片，避免无谓 double 缓冲分配）
    {
        const auto calWin = readExactWindow(record, clampedFirst, calEnd, wantMask, false, cancel);
        if (calWin.cancelled || (cancel && cancel->load(std::memory_order_relaxed))) {
            report.cancelled = true;
            return report;
        }
        for (const auto &span : calWin.spans) {
            for (int k = 0; k < states.size(); ++k) {
                const int ch = states[k].ch;
                if (ch >= span.channels.size()) continue;
                const auto &rawVec = span.channels.at(ch);
                if (rawVec.isEmpty()) continue;
                states[k].analyzer.feedCalibrationInt16(
                    rawVec.constData(), rawVec.size(), states[k].scale, states[k].offset);
            }
        }
        for (auto &st : states) st.analyzer.finalizeCalibration();
    }

    if (progressCb) progressCb(1, 0, totalPointsToScan);

    // 4. 阶段 2：按段内数据块流式扫描全区间（复用读取缓冲 + 整型 ADC 阈值快路径，提速 5–10×）
    QByteArray rawBlk;
    QVector<qint16> alignedSamples;
    auto feedBytesAsInt16 = [&](ContinuityStreamAnalyzer &analyzer, const uchar *srcBytes,
                                int pts, quint64 globalFirst, double scale, double offset) {
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
        if ((reinterpret_cast<quintptr>(srcBytes) & (alignof(qint16) - 1)) == 0) {
            analyzer.feedScanChunkInt16(reinterpret_cast<const qint16 *>(srcBytes),
                                        pts, globalFirst, scale, offset);
            return;
        }
#endif
        if (alignedSamples.size() < pts) alignedSamples.resize(pts);
        qFromLittleEndian<quint16>(srcBytes, pts, alignedSamples.data());
        analyzer.feedScanChunkInt16(alignedSamples.constData(), pts, globalFirst, scale, offset);
    };

    quint64 donePoints = 0;
    quint64 expectedNextPoint = clampedFirst;
    bool startedStream = false;
    int lastPct = 1;
    QElapsedTimer progClock;
    progClock.start();

    const int wantedChCount = states.size();
    char countBuf[4];
    for (auto it = firstSegIt; it != segments.cend() && it->firstPoint < clampedEnd; ++it) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            report.cancelled = true;
            return report;
        }
        const quint64 segBeginGlobal = qMax(clampedFirst, it->firstPoint);
        const quint64 segEndGlobal = qMin(clampedEnd, it->firstPoint + it->pointCount);
        if (segEndGlobal <= segBeginGlobal) continue;

        if (startedStream && segBeginGlobal != expectedNextPoint) {
            for (auto &st : states) st.analyzer.resetContinuityBridge();
        }
        startedStream = true;

        RecordFile file(it->filePath);
        SegmentHeader header{};
        QString problem;
        if (!file.open(QIODevice::ReadOnly)) problem = file.errorString();
        else problem = readSegmentHeader(file, header);
        if (problem.isEmpty() &&
            (header.recordId != info.recordId || header.index != it->index ||
             header.firstPoint != it->firstPoint || header.pointCount != it->pointCount ||
             header.channelMask != info.channelMask || header.sampleRate != info.sampleRate))
            problem = QStringLiteral("分段文件头与元数据不匹配");
        if (!problem.isEmpty()) {
            report.warnings.append(QStringLiteral("第 %1 段扫描失败：%2").arg(it->index).arg(problem));
            for (auto &st : states) st.analyzer.resetContinuityBridge();
            expectedNextPoint = segEndGlobal;
            continue;
        }

        const quint32 localFirst = quint32(segBeginGlobal - it->firstPoint);
        const quint32 localEnd = quint32(segEndGlobal - it->firstPoint);
        const quint32 fileChCount = qPopulationCount(header.channelMask);
        const qint64 fileSize = file.size();
        quint32 posInSeg = 0;

        while (posInSeg < header.pointCount && posInSeg < localEnd) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                report.cancelled = true;
                return report;
            }
            if (file.read(countBuf, 4) != 4) {
                report.warnings.append(QStringLiteral("第 %1 段数据块头不完整").arg(it->index));
                break;
            }
            const quint32 blkPts = qFromLittleEndian<quint32>(countBuf);
            const qint64 blkBytes = qint64(blkPts) * fileChCount * 2;
            if (!blkPts || blkPts > kMaxBlockPoints || blkPts > header.pointCount - posInSeg ||
                blkBytes > fileSize - file.pos()) {
                report.warnings.append(QStringLiteral("第 %1 段数据块长度异常").arg(it->index));
                break;
            }

            const quint32 begin = qMax(localFirst, posInSeg);
            const quint32 finish = qMin(localEnd, posInSeg + blkPts);
            const bool needAdvance = (posInSeg + blkPts < localEnd) && (posInSeg + blkPts < header.pointCount);

            if (begin < finish) {
                const quint32 slicePts = finish - begin;
                const quint64 sliceGlobalStart = it->firstPoint + begin;
                const qint64 blockDataPos = file.pos();

                if (wantedChCount * 2 < int(fileChCount) && blkBytes >= 32768) {
                    const qint64 sliceBytes = qint64(slicePts) * 2;
                    if (rawBlk.size() < int(sliceBytes)) rawBlk.resize(int(sliceBytes));
                    quint32 slot = 0;
                    for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch) {
                        const quint32 bit = 1u << ch;
                        if (!(header.channelMask & bit)) continue;
                        const int stIdx = chToState[ch];
                        if (stIdx >= 0) {
                            const qint64 targetPos = blockDataPos +
                                (qint64(slot) * blkPts + qint64(begin - posInSeg)) * 2;
                            if (file.pos() != targetPos && !file.seek(targetPos)) {
                                problem = QStringLiteral("无法定位通道数据偏移");
                                break;
                            }
                            if (file.read(rawBlk.data(), sliceBytes) != sliceBytes) {
                                problem = QStringLiteral("通道数据块读取不完整");
                                break;
                            }
                            feedBytesAsInt16(states[stIdx].analyzer,
                                             reinterpret_cast<const uchar *>(rawBlk.constData()),
                                             int(slicePts), sliceGlobalStart,
                                             states[stIdx].scale, states[stIdx].offset);
                        }
                        ++slot;
                    }
                    if (!problem.isEmpty()) {
                        report.warnings.append(QStringLiteral("第 %1 段读取失败：%2").arg(it->index).arg(problem));
                        break;
                    }
                    if (needAdvance && file.pos() != blockDataPos + blkBytes &&
                        !file.seek(blockDataPos + blkBytes)) {
                        report.warnings.append(QStringLiteral("第 %1 段定位下一块失败").arg(it->index));
                        break;
                    }
                } else {
                    if (rawBlk.size() < int(blkBytes)) rawBlk.resize(int(blkBytes));
                    if (file.read(rawBlk.data(), blkBytes) != blkBytes) {
                        report.warnings.append(QStringLiteral("第 %1 段数据块读取不完整").arg(it->index));
                        break;
                    }
                    const auto *basePtr = reinterpret_cast<const uchar *>(rawBlk.constData());
                    quint32 slot = 0;
                    for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch) {
                        const quint32 bit = 1u << ch;
                        if (!(header.channelMask & bit)) continue;
                        const int stIdx = chToState[ch];
                        if (stIdx >= 0) {
                            const qint64 byteOff = (qint64(slot) * blkPts + qint64(begin - posInSeg)) * 2;
                            feedBytesAsInt16(states[stIdx].analyzer, basePtr + byteOff,
                                             int(slicePts), sliceGlobalStart,
                                             states[stIdx].scale, states[stIdx].offset);
                        }
                        ++slot;
                    }
                }

                donePoints += slicePts;
                if (progressCb && totalPointsToScan > 0) {
                    const int pct = qBound(1, int((donePoints * 99ULL) / totalPointsToScan), 99);
                    if (pct != lastPct || progClock.elapsed() >= 60) {
                        lastPct = pct;
                        progClock.restart();
                        progressCb(pct, donePoints, totalPointsToScan);
                    }
                }
            } else if (needAdvance) {
                if (!file.seek(file.pos() + blkBytes)) {
                    report.warnings.append(QStringLiteral("第 %1 段定位数据块失败").arg(it->index));
                    break;
                }
            }
            posInSeg += blkPts;
        }
        expectedNextPoint = segEndGlobal;
    }

    report.scannedPointsPerChannel = donePoints;

    // 5. 汇总所有通道结果与事件（若有绝对时标则用多锚点精确插值校准每条事件时间戳）
    for (auto &st : states) {
        st.analyzer.finalizeScan();
        const auto &sum = st.analyzer.summary();
        report.channels.append(sum);
        if (sum.hasPeriodicSpacing() && info.sampleRate > 0) {
            const double spacingSec = double(sum.dominantSpacingPts) / double(info.sampleRate);
            report.warnings.append(QStringLiteral(
                "%1 检测到周期性断点：主间隔 %2 点（%3），疑似周期性 DMA/总线瓶颈或前端缓存溢出")
                .arg(sum.channelName)
                .arg(sum.dominantSpacingPts)
                .arg(ScopeDsp::formatSiValue(spacingSec, QStringLiteral("s"), 4)));
        }
        for (ContinuityEvent ev : st.analyzer.events()) {
            if (record.hasAbsoluteTime()) {
                const qint64 utcNs = record.sampleIndexToUtcEpochNs(ev.sampleIndex);
                if (utcNs >= 0) ev.utcEpochNs = utcNs;
            }
            report.events.append(std::move(ev));
        }
    }

    std::sort(report.events.begin(), report.events.end(),
              [](const ContinuityEvent &a, const ContinuityEvent &b) {
                  if (a.sampleIndex != b.sampleIndex) return a.sampleIndex < b.sampleIndex;
                  return a.channel < b.channel;
              });

    if (progressCb) progressCb(100, donePoints, totalPointsToScan);
    return report;
}

// ============================================================================
// SmbRoundPrefetchCache (64 MiB 线程安全 LRU 预取缓存)
// ============================================================================

struct SmbRoundPrefetchCache::Impl {
    struct Entry {
        QString key;
        QString directory;
        quint64 approxBytes = 0;
        std::shared_ptr<const SmbReplayRecording> rec;
        SmbReplayWindow win;
    };

    mutable QMutex mutex;
    quint64 maxBytes = 64ULL * 1024ULL * 1024ULL;
    quint64 currentBytes = 0;
    std::list<Entry> lru;
    QHash<QString, std::list<Entry>::iterator> index;

    static QString makeKey(const QString &dir, quint32 round, quint32 mask)
    {
        return QStringLiteral("%1|%2|%3").arg(dir).arg(round).arg(mask);
    }

    static quint64 estimateBytes(const SmbReplayWindow &win)
    {
        quint64 total = 8192ULL;
        for (const auto &sp : win.spans) {
            for (const auto &ch : sp.channels)
                total += quint64(ch.size()) * sizeof(qint16);
        }
        return total;
    }
};

SmbRoundPrefetchCache::SmbRoundPrefetchCache(quint64 maxBytes)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->maxBytes = qMax<quint64>(1024ULL * 1024ULL, maxBytes);
}

SmbRoundPrefetchCache::~SmbRoundPrefetchCache() = default;

bool SmbRoundPrefetchCache::lookup(const QString &directory, quint32 round, quint32 channelMask,
                                   std::shared_ptr<const SmbReplayRecording> &outRec,
                                   SmbReplayWindow &outWin)
{
    QMutexLocker lk(&m_impl->mutex);
    const QString key = Impl::makeKey(directory, round, channelMask);
    auto it = m_impl->index.find(key);
    if (it == m_impl->index.end()) return false;
    m_impl->lru.splice(m_impl->lru.begin(), m_impl->lru, it.value());
    outRec = it.value()->rec;
    outWin = it.value()->win;
    return true;
}

bool SmbRoundPrefetchCache::contains(const QString &directory, quint32 round, quint32 channelMask) const
{
    QMutexLocker lk(&m_impl->mutex);
    return m_impl->index.contains(Impl::makeKey(directory, round, channelMask));
}

void SmbRoundPrefetchCache::insert(const QString &directory, quint32 round, quint32 channelMask,
                                   const std::shared_ptr<const SmbReplayRecording> &rec,
                                   const SmbReplayWindow &win)
{
    if (!rec || !rec->error.isEmpty()) return;
    const quint64 bytes = Impl::estimateBytes(win);
    if (bytes > m_impl->maxBytes) return;

    QMutexLocker lk(&m_impl->mutex);
    const QString key = Impl::makeKey(directory, round, channelMask);
    auto existing = m_impl->index.find(key);
    if (existing != m_impl->index.end()) {
        m_impl->currentBytes = (m_impl->currentBytes >= existing.value()->approxBytes)
            ? (m_impl->currentBytes - existing.value()->approxBytes) : 0;
        m_impl->lru.erase(existing.value());
        m_impl->index.erase(existing);
    }

    while (m_impl->currentBytes + bytes > m_impl->maxBytes && !m_impl->lru.empty()) {
        const auto &back = m_impl->lru.back();
        m_impl->currentBytes = (m_impl->currentBytes >= back.approxBytes)
            ? (m_impl->currentBytes - back.approxBytes) : 0;
        m_impl->index.remove(back.key);
        m_impl->lru.pop_back();
    }

    Impl::Entry e;
    e.key = key;
    e.directory = directory;
    e.approxBytes = bytes;
    e.rec = rec;
    e.win = win;
    m_impl->lru.push_front(std::move(e));
    m_impl->index.insert(key, m_impl->lru.begin());
    m_impl->currentBytes += bytes;
}

void SmbRoundPrefetchCache::invalidateDirectory(const QString &directory)
{
    QMutexLocker lk(&m_impl->mutex);
    for (auto it = m_impl->lru.begin(); it != m_impl->lru.end(); ) {
        if (it->directory == directory) {
            m_impl->currentBytes = (m_impl->currentBytes >= it->approxBytes)
                ? (m_impl->currentBytes - it->approxBytes) : 0;
            m_impl->index.remove(it->key);
            it = m_impl->lru.erase(it);
        } else {
            ++it;
        }
    }
}

void SmbRoundPrefetchCache::clear()
{
    QMutexLocker lk(&m_impl->mutex);
    m_impl->lru.clear();
    m_impl->index.clear();
    m_impl->currentBytes = 0;
}

quint64 SmbRoundPrefetchCache::totalBytes() const
{
    QMutexLocker lk(&m_impl->mutex);
    return m_impl->currentBytes;
}

int SmbRoundPrefetchCache::entryCount() const
{
    QMutexLocker lk(&m_impl->mutex);
    return m_impl->index.size();
}
