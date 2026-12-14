#include "protocol_decode_store.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStandardPaths>
#include <QVariant>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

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
#endif

namespace {

constexpr int kWddecMetaVersion = 1;
constexpr quint64 kMaxDecodeCacheBytes = 2048ULL * 1024ULL * 1024ULL;    // 2 GiB
constexpr quint64 kTargetDecodeCacheBytes = 1536ULL * 1024ULL * 1024ULL; // 1.5 GiB
constexpr size_t kWriteBufBytes = 131072u;                               // 128 KiB

QMutex s_cacheDirMutex;
QString s_cacheDirOverride;

QString storeBasePath(const QString &cacheKey)
{
    return QDir(ProtocolDecodeCache::cacheDirectory()).filePath(cacheKey);
}

inline void appendHex32(QString &dst, quint32 val, int bits)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    const int clampedBits = qBound(1, bits, 32);
    const quint32 mask = (clampedBits == 32) ? 0xFFFFFFFFu : ((1u << clampedBits) - 1u);
    const quint32 v = val & mask;
    const int hexWidth = (clampedBits + 3) / 4;
    if (!dst.isEmpty()) dst.append(QLatin1Char(' '));
    QChar buf[8];
    for (int i = hexWidth - 1; i >= 0; --i)
        buf[hexWidth - 1 - i] = QLatin1Char(kHex[(v >> (i * 4)) & 0xFu]);
    dst.append(buf, hexWidth);
}

inline void appendAscii32(QString &dst, quint32 val, int bits)
{
    const int clamped = qBound(1, bits, 32);
    if (clamped <= 8) {
        const quint8 b = static_cast<quint8>(val & ((1u << clamped) - 1u));
        dst.append((b >= 0x20 && b <= 0x7E) ? QLatin1Char(char(b)) : QLatin1Char('.'));
        return;
    }
    if ((clamped % 8) == 0) {
        const int byteCount = clamped / 8;
        QChar buf[4];
        for (int i = byteCount - 1; i >= 0; --i) {
            const quint8 b = static_cast<quint8>((val >> (i * 8)) & 0xFFu);
            buf[byteCount - 1 - i] = (b >= 0x20 && b <= 0x7E) ? QLatin1Char(char(b)) : QLatin1Char('.');
        }
        dst.append(buf, byteCount);
        return;
    }
    dst.append(QLatin1Char('.'));
}

inline void setErrBit(std::vector<quint8> &bm, quint64 groupIdx, quint64 shift)
{
    const quint64 blk = groupIdx >> shift;
    const size_t byteIdx = size_t(blk >> 3);
    if (byteIdx >= bm.size())
        bm.resize(byteIdx + 64u, 0u);
    bm[byteIdx] |= quint8(1u << (blk & 7ULL));
}

inline bool queryErrBitRange(const std::vector<quint8> &bm, quint64 lo, quint64 hi, quint64 shift)
{
    if (bm.empty() || hi <= lo) return false;
    const quint64 blkLo = lo >> shift;
    const quint64 blkHi = (hi - 1ULL) >> shift;
    const quint64 maxBlk = quint64(bm.size()) * 8ULL;
    if (blkLo >= maxBlk) return false;
    const quint64 endBlk = std::min(blkHi, maxBlk - 1ULL);
    for (quint64 b = blkLo; b <= endBlk; ++b) {
        if (bm[size_t(b >> 3)] & quint8(1u << (b & 7ULL)))
            return true;
    }
    return false;
}

bool writeBinaryFileAtomic(const QString &path, const void *data, size_t len)
{
    QSaveFile sf(path);
    if (!sf.open(QIODevice::WriteOnly)) return false;
    if (len > 0 && sf.write(reinterpret_cast<const char *>(data), qint64(len)) != qint64(len)) {
        sf.cancelWriting();
        return false;
    }
    return sf.commit();
}

} // namespace

// ============================================================================
// ProtocolDecodeCache
// ============================================================================

namespace ProtocolDecodeCache {

QString cacheDirectory()
{
    QMutexLocker lk(&s_cacheDirMutex);
    if (!s_cacheDirOverride.isEmpty())
        return s_cacheDirOverride;
    QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (base.isEmpty()) base = QDir::tempPath();
    return base + QStringLiteral("/WD6522ScopeV3/decode_cache");
}

void setCacheDirectoryOverride(const QString &dir)
{
    QMutexLocker lk(&s_cacheDirMutex);
    s_cacheDirOverride = dir;
}

void pruneDiskCache(const QString &protectKey)
{
    static QMutex s_pruneMutex;
    if (!s_pruneMutex.tryLock()) return;
    struct UnlockGuard {
        QMutex *m;
        ~UnlockGuard() { m->unlock(); }
    } guard{&s_pruneMutex};

    const QDir dir(cacheDirectory());
    if (!dir.exists()) return;

    struct GroupEntry {
        QString key;
        qint64 mtimeMs = 0;
        quint64 totalBytes = 0;
        QStringList files;
    };
    QHash<QString, GroupEntry> groups;
    quint64 grandTotal = 0;

    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : entries) {
        const QString name = fi.fileName();
        const int dot = name.indexOf(QLatin1Char('.'));
        const QString key = (dot > 0) ? name.left(dot) : name;
        const quint64 sz = quint64(qMax<qint64>(0, fi.size()));
        grandTotal += sz;
        auto &g = groups[key];
        g.key = key;
        g.totalBytes += sz;
        g.mtimeMs = qMax(g.mtimeMs, fi.lastModified().toMSecsSinceEpoch());
        g.files.append(fi.absoluteFilePath());
    }
    if (grandTotal <= kMaxDecodeCacheBytes) return;

    QVector<GroupEntry> sorted;
    sorted.reserve(groups.size());
    for (auto it = groups.cbegin(); it != groups.cend(); ++it) {
        if (!protectKey.isEmpty() && it.key() == protectKey) continue;
        sorted.append(it.value());
    }
    std::sort(sorted.begin(), sorted.end(), [](const GroupEntry &a, const GroupEntry &b) {
        return a.mtimeMs < b.mtimeMs;
    });

    for (const GroupEntry &g : sorted) {
        if (grandTotal <= kTargetDecodeCacheBytes) break;
        bool allRemoved = true;
        for (const QString &fp : g.files) {
            if (!QFile::remove(fp))
                allRemoved = false;
        }
        if (allRemoved)
            grandTotal = (grandTotal > g.totalBytes) ? (grandTotal - g.totalBytes) : 0ULL;
    }
}

void clearAll()
{
    const QDir dir(cacheDirectory());
    if (!dir.exists()) return;
    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : entries)
        QFile::remove(fi.absoluteFilePath());
}

} // namespace ProtocolDecodeCache

// ============================================================================
// PagedPodStream
// ============================================================================

PagedPodStream::PagedPodStream(quint32 recordSizeBytes)
    : m_recSize(qMax(1u, recordSizeBytes))
    , m_recsPerPage(qMax(1u, kPageBytes / qMax(1u, recordSizeBytes)))
{
}

PagedPodStream::~PagedPodStream()
{
    closeWriter();
    QMutexLocker lk(&m_readMutex);
#ifdef Q_OS_WIN
    if (m_readHandle && m_readHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(m_readHandle));
        m_readHandle = nullptr;
    }
#else
    if (m_readHandle) {
        std::fclose(static_cast<FILE *>(m_readHandle));
        m_readHandle = nullptr;
    }
#endif
}

void PagedPodStream::closeAll()
{
    closeWriter();
    QMutexLocker lk(&m_readMutex);
#ifdef Q_OS_WIN
    if (m_readHandle && m_readHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(m_readHandle));
        m_readHandle = nullptr;
    }
#else
    if (m_readHandle) {
        std::fclose(static_cast<FILE *>(m_readHandle));
        m_readHandle = nullptr;
    }
#endif
    m_pages.clear();
    m_lruClock = 0;
}

bool PagedPodStream::openForWrite(const QString &filePath)
{
    closeWriter();
    {
        QMutexLocker lk(&m_readMutex);
#ifdef Q_OS_WIN
        if (m_readHandle && m_readHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(static_cast<HANDLE>(m_readHandle));
            m_readHandle = nullptr;
        }
#else
        if (m_readHandle) {
            std::fclose(static_cast<FILE *>(m_readHandle));
            m_readHandle = nullptr;
        }
#endif
        m_pages.clear();
        m_lruClock = 0;
    }

    m_filePath = filePath;
    m_writtenCount = 0;
    m_publishedCount.store(0, std::memory_order_release);
    m_writeBuf.clear();
    m_writeBuf.reserve(kWriteBufBytes);

    QDir().mkpath(QFileInfo(filePath).absolutePath());
#ifdef Q_OS_WIN
    const QString native = QDir::toNativeSeparators(filePath);
    HANDLE h = CreateFileW(
        reinterpret_cast<const wchar_t *>(native.utf16()),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    m_writeHandle = static_cast<void *>(h);
#else
    FILE *f = std::fopen(filePath.toLocal8Bit().constData(), "wb");
    if (!f) return false;
    m_writeHandle = static_cast<void *>(f);
#endif
    m_diskBacked = true;
    return true;
}

bool PagedPodStream::openForReadOnly(const QString &filePath, quint64 recordCount)
{
    closeWriter();
    {
        QMutexLocker lk(&m_readMutex);
#ifdef Q_OS_WIN
        if (m_readHandle && m_readHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(static_cast<HANDLE>(m_readHandle));
            m_readHandle = nullptr;
        }
#else
        if (m_readHandle) {
            std::fclose(static_cast<FILE *>(m_readHandle));
            m_readHandle = nullptr;
        }
#endif
        m_pages.clear();
        m_lruClock = 0;
    }

    m_filePath = filePath;
    m_diskBacked = true;
    m_writtenCount = recordCount;
    m_publishedCount.store(recordCount, std::memory_order_release);
    QMutexLocker lk(&m_readMutex);
    return ensureReaderOpenLocked();
}

bool PagedPodStream::appendBatch(const void *data, quint64 count)
{
    if (!data || count == 0) return true;
    if (!m_writeHandle) return false;

    const quint8 *src = static_cast<const quint8 *>(data);
    quint64 remainingBytes = count * quint64(m_recSize);

    auto writeAll = [&](const quint8 *buf, quint64 nBytes) -> bool {
        quint64 off = 0;
        while (off < nBytes) {
#ifdef Q_OS_WIN
            const DWORD chunk = DWORD(std::min<quint64>(nBytes - off, 16ULL * 1024ULL * 1024ULL));
            DWORD written = 0;
            if (!WriteFile(static_cast<HANDLE>(m_writeHandle), buf + off, chunk, &written, nullptr) ||
                written == 0)
                return false;
            off += quint64(written);
#else
            const size_t chunk = size_t(std::min<quint64>(nBytes - off, 16ULL * 1024ULL * 1024ULL));
            const size_t written = std::fwrite(buf + off, 1, chunk, static_cast<FILE *>(m_writeHandle));
            if (written == 0) return false;
            off += quint64(written);
#endif
        }
        return true;
    };

    if (!m_writeBuf.empty() && m_writeBuf.size() + remainingBytes >= kWriteBufBytes) {
        const size_t fill = kWriteBufBytes - m_writeBuf.size();
        m_writeBuf.insert(m_writeBuf.end(), src, src + fill);
        if (!writeAll(m_writeBuf.data(), m_writeBuf.size())) return false;
        m_writeBuf.clear();
        src += fill;
        remainingBytes -= fill;
    }

    if (remainingBytes >= kWriteBufBytes) {
        if (!writeAll(src, remainingBytes)) return false;
    } else if (remainingBytes > 0) {
        m_writeBuf.insert(m_writeBuf.end(), src, src + remainingBytes);
    }

    m_writtenCount += count;
    return true;
}

bool PagedPodStream::flushWriter()
{
    if (!m_writeHandle) return true;
    if (!m_writeBuf.empty()) {
        quint64 off = 0;
        const quint64 nBytes = m_writeBuf.size();
        while (off < nBytes) {
#ifdef Q_OS_WIN
            const DWORD chunk = DWORD(std::min<quint64>(nBytes - off, 16ULL * 1024ULL * 1024ULL));
            DWORD written = 0;
            if (!WriteFile(static_cast<HANDLE>(m_writeHandle), m_writeBuf.data() + off, chunk, &written, nullptr) ||
                written == 0)
                return false;
            off += quint64(written);
#else
            const size_t written = std::fwrite(m_writeBuf.data() + off, 1, size_t(nBytes - off),
                                               static_cast<FILE *>(m_writeHandle));
            if (written == 0) return false;
            off += quint64(written);
#endif
        }
        m_writeBuf.clear();
    }
#ifndef Q_OS_WIN
    std::fflush(static_cast<FILE *>(m_writeHandle));
#endif
    m_publishedCount.store(m_writtenCount, std::memory_order_release);
    return true;
}

void PagedPodStream::closeWriter()
{
    if (!m_writeHandle) return;
    flushWriter();
#ifdef Q_OS_WIN
    CloseHandle(static_cast<HANDLE>(m_writeHandle));
#else
    std::fclose(static_cast<FILE *>(m_writeHandle));
#endif
    m_writeHandle = nullptr;
    m_writeBuf.clear();
    m_writeBuf.shrink_to_fit();
}

bool PagedPodStream::ensureReaderOpenLocked() const
{
#ifdef Q_OS_WIN
    if (m_readHandle && m_readHandle != INVALID_HANDLE_VALUE)
        return true;
    if (m_filePath.isEmpty()) return false;
    const QString native = QDir::toNativeSeparators(m_filePath);
    HANDLE h = CreateFileW(
        reinterpret_cast<const wchar_t *>(native.utf16()),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    m_readHandle = static_cast<void *>(h);
    return true;
#else
    if (m_readHandle) return true;
    if (m_filePath.isEmpty()) return false;
    FILE *f = std::fopen(m_filePath.toLocal8Bit().constData(), "rb");
    if (!f) return false;
    m_readHandle = static_cast<void *>(f);
    return true;
#endif
}

bool PagedPodStream::loadPageLocked(quint64 pageIdx, CachedPage &slot) const
{
    if (!ensureReaderOpenLocked()) return false;
    const quint64 pageByteSpan = quint64(m_recsPerPage) * quint64(m_recSize);
    const quint64 fileOffset = pageIdx * pageByteSpan;
    const quint64 pubBytes = m_publishedCount.load(std::memory_order_acquire) * quint64(m_recSize);
    if (fileOffset >= pubBytes) return false;
    const quint32 wantBytes = quint32(std::min<quint64>(pageByteSpan, pubBytes - fileOffset));

    if (slot.bytes.size() < pageByteSpan)
        slot.bytes.resize(size_t(pageByteSpan));

#ifdef Q_OS_WIN
    LARGE_INTEGER li{};
    li.QuadPart = LONGLONG(fileOffset);
    if (!SetFilePointerEx(static_cast<HANDLE>(m_readHandle), li, nullptr, FILE_BEGIN))
        return false;
    quint32 gotTotal = 0;
    while (gotTotal < wantBytes) {
        DWORD got = 0;
        if (!ReadFile(static_cast<HANDLE>(m_readHandle),
                      slot.bytes.data() + gotTotal,
                      wantBytes - gotTotal, &got, nullptr) || got == 0)
            break;
        gotTotal += quint32(got);
    }
    if (gotTotal == 0) return false;
    slot.pageIdx = pageIdx;
    slot.validBytes = gotTotal;
    return true;
#else
    if (std::fseek(static_cast<FILE *>(m_readHandle), long(fileOffset), SEEK_SET) != 0)
        return false;
    const size_t got = std::fread(slot.bytes.data(), 1, wantBytes, static_cast<FILE *>(m_readHandle));
    if (got == 0) return false;
    slot.pageIdx = pageIdx;
    slot.validBytes = quint32(got);
    return true;
#endif
}

bool PagedPodStream::readOne(quint64 index, void *outRecord) const
{
    if (!outRecord) return false;
    const quint64 total = m_publishedCount.load(std::memory_order_acquire);
    if (index >= total) return false;

    const quint64 pageIdx = index / quint64(m_recsPerPage);
    const quint32 inPageOff = quint32(index % quint64(m_recsPerPage)) * m_recSize;

    QMutexLocker lk(&m_readMutex);
    const quint64 tick = ++m_lruClock;
    int hitIdx = -1;
    int victimIdx = 0;
    quint64 oldestTick = std::numeric_limits<quint64>::max();

    for (int i = 0; i < int(m_pages.size()); ++i) {
        if (m_pages[size_t(i)].pageIdx == pageIdx) {
            hitIdx = i;
            break;
        }
        if (m_pages[size_t(i)].lastUse < oldestTick) {
            oldestTick = m_pages[size_t(i)].lastUse;
            victimIdx = i;
        }
    }

    if (hitIdx >= 0) {
        CachedPage &p = m_pages[size_t(hitIdx)];
        if (inPageOff + m_recSize <= p.validBytes) {
            p.lastUse = tick;
            std::memcpy(outRecord, p.bytes.data() + inPageOff, m_recSize);
            return true;
        }
        // 流式追加导致尾页增长：刷新该页
        if (!loadPageLocked(pageIdx, p) || inPageOff + m_recSize > p.validBytes)
            return false;
        p.lastUse = tick;
        std::memcpy(outRecord, p.bytes.data() + inPageOff, m_recSize);
        return true;
    }

    int targetSlot = victimIdx;
    if (int(m_pages.size()) < kMaxCachedPages) {
        targetSlot = int(m_pages.size());
        m_pages.emplace_back();
    }
    CachedPage &slot = m_pages[size_t(targetSlot)];
    if (!loadPageLocked(pageIdx, slot) || inPageOff + m_recSize > slot.validBytes)
        return false;
    slot.lastUse = tick;
    std::memcpy(outRecord, slot.bytes.data() + inPageOff, m_recSize);
    return true;
}

quint64 PagedPodStream::readRange(quint64 firstIndex, quint64 count, void *outBuf) const
{
    if (!outBuf || count == 0) return 0;
    const quint64 total = m_publishedCount.load(std::memory_order_acquire);
    if (firstIndex >= total) return 0;
    const quint64 want = std::min(count, total - firstIndex);

    // 小批量走页缓存；大批量顺序读直接用读句柄一次读出避免污染随机页缓存
    if (want <= quint64(m_recsPerPage) * 2ULL) {
        quint8 *dst = static_cast<quint8 *>(outBuf);
        quint64 done = 0;
        QMutexLocker lk(&m_readMutex);
        while (done < want) {
            const quint64 idx = firstIndex + done;
            const quint64 pageIdx = idx / quint64(m_recsPerPage);
            const quint32 inPageRec = quint32(idx % quint64(m_recsPerPage));
            const quint64 take = std::min<quint64>(want - done, quint64(m_recsPerPage - inPageRec));
            const quint32 offBytes = inPageRec * m_recSize;
            const quint32 needBytes = quint32(take) * m_recSize;

            const quint64 tick = ++m_lruClock;
            int hitIdx = -1;
            int victimIdx = 0;
            quint64 oldestTick = std::numeric_limits<quint64>::max();
            for (int i = 0; i < int(m_pages.size()); ++i) {
                if (m_pages[size_t(i)].pageIdx == pageIdx) { hitIdx = i; break; }
                if (m_pages[size_t(i)].lastUse < oldestTick) {
                    oldestTick = m_pages[size_t(i)].lastUse;
                    victimIdx = i;
                }
            }
            CachedPage *p = nullptr;
            if (hitIdx >= 0) {
                p = &m_pages[size_t(hitIdx)];
                if (offBytes + needBytes > p->validBytes) {
                    if (!loadPageLocked(pageIdx, *p)) break;
                }
            } else {
                int targetSlot = victimIdx;
                if (int(m_pages.size()) < kMaxCachedPages) {
                    targetSlot = int(m_pages.size());
                    m_pages.emplace_back();
                }
                p = &m_pages[size_t(targetSlot)];
                if (!loadPageLocked(pageIdx, *p)) break;
            }
            if (offBytes + needBytes > p->validBytes) break;
            p->lastUse = tick;
            std::memcpy(dst + done * m_recSize, p->bytes.data() + offBytes, needBytes);
            done += take;
        }
        return done;
    }

    QMutexLocker lk(&m_readMutex);
    if (!ensureReaderOpenLocked()) return 0;
    const quint64 fileOffset = firstIndex * quint64(m_recSize);
    const quint64 wantBytes = want * quint64(m_recSize);
    quint8 *dst = static_cast<quint8 *>(outBuf);
    quint64 gotBytes = 0;
#ifdef Q_OS_WIN
    LARGE_INTEGER li{};
    li.QuadPart = LONGLONG(fileOffset);
    if (!SetFilePointerEx(static_cast<HANDLE>(m_readHandle), li, nullptr, FILE_BEGIN))
        return 0;
    while (gotBytes < wantBytes) {
        const DWORD chunk = DWORD(std::min<quint64>(wantBytes - gotBytes, 16ULL * 1024ULL * 1024ULL));
        DWORD got = 0;
        if (!ReadFile(static_cast<HANDLE>(m_readHandle), dst + gotBytes, chunk, &got, nullptr) || got == 0)
            break;
        gotBytes += quint64(got);
    }
#else
    if (std::fseek(static_cast<FILE *>(m_readHandle), long(fileOffset), SEEK_SET) != 0)
        return 0;
    gotBytes = std::fread(dst, 1, size_t(wantBytes), static_cast<FILE *>(m_readHandle));
#endif
    return gotBytes / quint64(m_recSize);
}

// ============================================================================
// SerialDecodeStore
// ============================================================================

SerialDecodeStore::SerialDecodeStore()
    : m_frames(sizeof(CompactSerialFrame))
    , m_packets(sizeof(CompactSerialPacket))
{
}

SerialDecodeStore::~SerialDecodeStore()
{
    m_frames.closeAll();
    m_packets.closeAll();
    if (m_cacheKey.startsWith(QLatin1String("ephem_")) && !m_basePath.isEmpty()) {
        QFile::remove(m_basePath + QStringLiteral(".sframes"));
        QFile::remove(m_basePath + QStringLiteral(".spkts"));
        QFile::remove(m_basePath + QStringLiteral(".serrb"));
        QFile::remove(m_basePath + QStringLiteral(".meta"));
    }
}

bool SerialDecodeStore::beginStreaming(const QString &cacheKey,
                                       double sampleRate,
                                       double baseTimeMs,
                                       int protocol,
                                       int baudRate,
                                       int dataBits,
                                       int parity,
                                       double stopBits,
                                       double packetGapChars,
                                       bool hasRx)
{
    m_cacheKey = cacheKey;
    m_basePath = storeBasePath(cacheKey);
    m_sampleRate = sampleRate > 0.0 ? sampleRate : 1000000.0;
    m_baseTimeMs = baseTimeMs;
    m_protocol = protocol;
    m_baudRate = qMax(50, baudRate);
    m_dataBits = qBound(5, dataBits, 9);
    m_parity = parity;
    m_stopBits = stopBits;
    m_packetGapChars = packetGapChars;
    m_hasRx = hasRx;
    m_elapsedMs = 0.0;
    m_errorFrames.store(0, std::memory_order_relaxed);
    m_errorPackets.store(0, std::memory_order_relaxed);
    m_scannedSamples.store(0, std::memory_order_relaxed);
    m_skippedIdleSamples.store(0, std::memory_order_relaxed);
    m_totalSamples.store(0, std::memory_order_relaxed);
    m_complete.store(false, std::memory_order_release);
    m_streaming.store(true, std::memory_order_release);

    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote.clear();
        m_pktErrBitmap.clear();
    }

    QFile::remove(m_basePath + QStringLiteral(".meta"));
    if (!m_frames.openForWrite(m_basePath + QStringLiteral(".sframes")))
        return false;
    if (!m_packets.openForWrite(m_basePath + QStringLiteral(".spkts")))
        return false;
    return true;
}

bool SerialDecodeStore::appendFrames(const CompactSerialFrame *frames, quint64 count)
{
    if (!frames || count == 0) return true;
    quint64 errs = 0;
    for (quint64 i = 0; i < count; ++i) {
        if (frames[i].hasError()) ++errs;
    }
    if (!m_frames.appendBatch(frames, count)) return false;
    if (errs) m_errorFrames.fetch_add(errs, std::memory_order_relaxed);
    return true;
}

bool SerialDecodeStore::appendPackets(const CompactSerialPacket *packets, quint64 count)
{
    if (!packets || count == 0) return true;
    const quint64 baseIdx = m_packets.writtenCount();
    quint64 errs = 0;
    for (quint64 i = 0; i < count; ++i) {
        if (packets[i].hasError()) ++errs;
    }
    if (!m_packets.appendBatch(packets, count)) return false;
    if (errs) {
        m_errorPackets.fetch_add(errs, std::memory_order_relaxed);
        QMutexLocker lk(&m_metaMutex);
        for (quint64 i = 0; i < count; ++i) {
            if (packets[i].hasError())
                setErrBit(m_pktErrBitmap, baseIdx + i, kErrBlockShift);
        }
    }
    return true;
}

void SerialDecodeStore::flushProgress(quint64 scannedSamples, quint64 skippedIdleSamples, quint64 totalSamples)
{
    m_frames.flushWriter();
    m_packets.flushWriter();
    m_scannedSamples.store(scannedSamples, std::memory_order_relaxed);
    m_skippedIdleSamples.store(skippedIdleSamples, std::memory_order_relaxed);
    m_totalSamples.store(totalSamples, std::memory_order_release);
}

bool SerialDecodeStore::finalizeAndPersist(const QString &summaryNote, double elapsedMs)
{
    m_frames.closeWriter();
    m_packets.closeWriter();
    m_elapsedMs = elapsedMs;
    std::vector<quint8> bmCopy;
    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote = summaryNote;
        bmCopy = m_pktErrBitmap;
    }
    m_streaming.store(false, std::memory_order_release);
    m_complete.store(true, std::memory_order_release);

    if (!bmCopy.empty())
        writeBinaryFileAtomic(m_basePath + QStringLiteral(".serrb"), bmCopy.data(), bmCopy.size());

    QJsonObject obj;
    obj.insert(QStringLiteral("version"), kWddecMetaVersion);
    obj.insert(QStringLiteral("bus"), QStringLiteral("serial"));
    obj.insert(QStringLiteral("complete"), true);
    obj.insert(QStringLiteral("sample_rate"), m_sampleRate);
    obj.insert(QStringLiteral("base_time_ms"), m_baseTimeMs);
    obj.insert(QStringLiteral("protocol"), m_protocol);
    obj.insert(QStringLiteral("baud_rate"), m_baudRate);
    obj.insert(QStringLiteral("data_bits"), m_dataBits);
    obj.insert(QStringLiteral("parity"), m_parity);
    obj.insert(QStringLiteral("stop_bits"), m_stopBits);
    obj.insert(QStringLiteral("packet_gap_chars"), m_packetGapChars);
    obj.insert(QStringLiteral("has_rx"), m_hasRx);
    obj.insert(QStringLiteral("frame_count"), QString::number(m_frames.publishedCount()));
    obj.insert(QStringLiteral("packet_count"), QString::number(m_packets.publishedCount()));
    obj.insert(QStringLiteral("error_frames"), QString::number(m_errorFrames.load()));
    obj.insert(QStringLiteral("error_packets"), QString::number(m_errorPackets.load()));
    obj.insert(QStringLiteral("skipped_idle_samples"), QString::number(m_skippedIdleSamples.load()));
    obj.insert(QStringLiteral("total_samples"), QString::number(m_totalSamples.load()));
    obj.insert(QStringLiteral("elapsed_ms"), elapsedMs);
    obj.insert(QStringLiteral("summary_note"), summaryNote);

    const QByteArray raw = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    const bool ok = writeBinaryFileAtomic(m_basePath + QStringLiteral(".meta"), raw.constData(), size_t(raw.size()));
    ProtocolDecodeCache::pruneDiskCache(m_cacheKey);
    return ok;
}

void SerialDecodeStore::markPartialFinished(const QString &summaryNote, double elapsedMs)
{
    m_frames.closeWriter();
    m_packets.closeWriter();
    m_elapsedMs = elapsedMs;
    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote = summaryNote;
    }
    m_streaming.store(false, std::memory_order_release);
    m_complete.store(false, std::memory_order_release);
}

std::shared_ptr<SerialDecodeStore> SerialDecodeStore::tryOpenCached(const QString &cacheKey,
                                                                    double expectedBaseTimeMs)
{
    if (cacheKey.isEmpty()) return {};
    const QString basePath = storeBasePath(cacheKey);
    QFile mf(basePath + QStringLiteral(".meta"));
    if (!mf.open(QIODevice::ReadOnly) || mf.size() <= 0 || mf.size() > 65536)
        return {};
    const QJsonObject obj = QJsonDocument::fromJson(mf.readAll()).object();
    if (obj.value(QStringLiteral("version")).toInt() != kWddecMetaVersion ||
        obj.value(QStringLiteral("bus")).toString() != QLatin1String("serial") ||
        !obj.value(QStringLiteral("complete")).toBool())
        return {};

    const quint64 frameCount = obj.value(QStringLiteral("frame_count")).toString().toULongLong();
    const quint64 packetCount = obj.value(QStringLiteral("packet_count")).toString().toULongLong();
    const QString framesPath = basePath + QStringLiteral(".sframes");
    const QString pktsPath = basePath + QStringLiteral(".spkts");
    const QFileInfo fiFrames(framesPath);
    const QFileInfo fiPkts(pktsPath);
    if (!fiFrames.exists() || !fiPkts.exists() ||
        quint64(fiFrames.size()) != frameCount * sizeof(CompactSerialFrame) ||
        quint64(fiPkts.size()) != packetCount * sizeof(CompactSerialPacket))
        return {};

    auto store = std::make_shared<SerialDecodeStore>();
    store->m_cacheKey = cacheKey;
    store->m_basePath = basePath;
    store->m_sampleRate = obj.value(QStringLiteral("sample_rate")).toDouble(1000000.0);
    store->m_baseTimeMs = expectedBaseTimeMs;
    store->m_protocol = obj.value(QStringLiteral("protocol")).toInt(0);
    store->m_baudRate = obj.value(QStringLiteral("baud_rate")).toInt(115200);
    store->m_dataBits = obj.value(QStringLiteral("data_bits")).toInt(8);
    store->m_parity = obj.value(QStringLiteral("parity")).toInt(0);
    store->m_stopBits = obj.value(QStringLiteral("stop_bits")).toDouble(1.0);
    store->m_packetGapChars = obj.value(QStringLiteral("packet_gap_chars")).toDouble(3.5);
    store->m_hasRx = obj.value(QStringLiteral("has_rx")).toBool(false);
    store->m_elapsedMs = obj.value(QStringLiteral("elapsed_ms")).toDouble(0.0);
    store->m_summaryNote = obj.value(QStringLiteral("summary_note")).toString();
    store->m_errorFrames.store(obj.value(QStringLiteral("error_frames")).toString().toULongLong(),
                               std::memory_order_relaxed);
    store->m_errorPackets.store(obj.value(QStringLiteral("error_packets")).toString().toULongLong(),
                                std::memory_order_relaxed);
    store->m_skippedIdleSamples.store(obj.value(QStringLiteral("skipped_idle_samples")).toString().toULongLong(),
                                      std::memory_order_relaxed);
    store->m_totalSamples.store(obj.value(QStringLiteral("total_samples")).toString().toULongLong(),
                                std::memory_order_relaxed);

    if (!store->m_frames.openForReadOnly(framesPath, frameCount) ||
        !store->m_packets.openForReadOnly(pktsPath, packetCount))
        return {};

    QFile bmFile(basePath + QStringLiteral(".serrb"));
    if (bmFile.open(QIODevice::ReadOnly) && bmFile.size() > 0 && bmFile.size() <= 16 * 1024 * 1024) {
        const QByteArray bm = bmFile.readAll();
        store->m_pktErrBitmap.assign(reinterpret_cast<const quint8 *>(bm.constData()),
                                     reinterpret_cast<const quint8 *>(bm.constData()) + bm.size());
    }
    store->m_complete.store(true, std::memory_order_release);
    store->m_streaming.store(false, std::memory_order_release);
    return store;
}

QString SerialDecodeStore::summaryNote() const
{
    QMutexLocker lk(&m_metaMutex);
    return m_summaryNote;
}

bool SerialDecodeStore::readFrame(quint64 idx, CompactSerialFrame &out) const
{
    return m_frames.readOne(idx, &out);
}

quint64 SerialDecodeStore::readFrames(quint64 firstIdx, quint64 count, CompactSerialFrame *out) const
{
    return m_frames.readRange(firstIdx, count, out);
}

bool SerialDecodeStore::readPacket(quint64 idx, CompactSerialPacket &out) const
{
    return m_packets.readOne(idx, &out);
}

quint64 SerialDecodeStore::lowerBoundFrameByTime(double timeMs) const
{
    const quint64 n = frameCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactSerialFrame f{};
        if (!readFrame(mid, f)) break;
        if (sampleToMs(f.startSample) < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

quint64 SerialDecodeStore::lowerBoundPacketByEndTime(double timeMs) const
{
    const quint64 n = packetCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactSerialPacket p{};
        if (!readPacket(mid, p)) break;
        if (sampleToMs(p.endSample) < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

quint64 SerialDecodeStore::lowerBoundPacketByStartTime(double timeMs) const
{
    const quint64 n = packetCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactSerialPacket p{};
        if (!readPacket(mid, p)) break;
        if (sampleToMs(p.startSample) < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool SerialDecodeStore::anyPacketErrorInRange(quint64 loPkt, quint64 hiPkt) const
{
    QMutexLocker lk(&m_metaMutex);
    return queryErrBitRange(m_pktErrBitmap, loPkt, hiPkt, kErrBlockShift);
}

QString SerialDecodeStore::formatPacketHex(quint64 pktIdx, int maxFrames) const
{
    CompactSerialPacket p{};
    if (!readPacket(pktIdx, p) || p.frameCount == 0) return QString();
    const quint64 limit = (maxFrames > 0) ? std::min<quint64>(p.frameCount, quint64(maxFrames))
                                          : quint64(p.frameCount);
    static constexpr char kHex[] = "0123456789ABCDEF";
    const bool wide = (m_dataBits > 8);
    QString out;
    out.reserve(int(limit) * (wide ? 4 : 3) + 16);

    quint64 collected = 0;
    if (!m_hasRx) {
        std::vector<CompactSerialFrame> buf(static_cast<size_t>(limit));
        const quint64 got = readFrames(p.firstFrameIdx, limit, buf.data());
        for (quint64 i = 0; i < got; ++i) {
            if (collected > 0) out.append(QLatin1Char(' '));
            const quint16 v = buf[size_t(i)].value;
            if (wide) {
                QChar h[3] = {QLatin1Char(kHex[(v >> 8) & 0xFu]),
                              QLatin1Char(kHex[(v >> 4) & 0xFu]),
                              QLatin1Char(kHex[v & 0xFu])};
                out.append(h, 3);
            } else {
                QChar h[2] = {QLatin1Char(kHex[(v >> 4) & 0xFu]),
                              QLatin1Char(kHex[v & 0xFu])};
                out.append(h, 2);
            }
            ++collected;
        }
    } else {
        // RS-422 全双工 TX/RX 交织存储：从 firstFrameIdx 起按 busId 筛选属于本包的帧
        const quint64 totalF = frameCount();
        quint64 cursor = p.firstFrameIdx;
        std::vector<CompactSerialFrame> chunk(256);
        while (collected < limit && cursor < totalF) {
            const quint64 got = readFrames(cursor, std::min<quint64>(256, totalF - cursor), chunk.data());
            if (got == 0) break;
            bool pastEnd = false;
            for (quint64 i = 0; i < got && collected < limit; ++i) {
                const auto &f = chunk[size_t(i)];
                if (f.startSample > p.endSample) { pastEnd = true; break; }
                if (f.busId != p.busId) continue;
                if (collected > 0) out.append(QLatin1Char(' '));
                const quint16 v = f.value;
                if (wide) {
                    QChar h[3] = {QLatin1Char(kHex[(v >> 8) & 0xFu]),
                                  QLatin1Char(kHex[(v >> 4) & 0xFu]),
                                  QLatin1Char(kHex[v & 0xFu])};
                    out.append(h, 3);
                } else {
                    QChar h[2] = {QLatin1Char(kHex[(v >> 4) & 0xFu]),
                                  QLatin1Char(kHex[v & 0xFu])};
                    out.append(h, 2);
                }
                ++collected;
            }
            if (pastEnd) break;
            cursor += got;
        }
    }
    if (p.frameCount > collected)
        out.append(QStringLiteral(" ...(+%1)").arg(p.frameCount - collected));
    return out;
}

QString SerialDecodeStore::formatPacketAscii(quint64 pktIdx, int maxFrames) const
{
    CompactSerialPacket p{};
    if (!readPacket(pktIdx, p) || p.frameCount == 0) return QString();
    const quint64 limit = (maxFrames > 0) ? std::min<quint64>(p.frameCount, quint64(maxFrames))
                                          : quint64(p.frameCount);
    QString out;
    out.reserve(int(limit) + 16);

    auto appendAsc = [&](quint16 v) {
        const quint8 ch = static_cast<quint8>(v & 0xFFu);
        if (ch >= 0x20 && ch <= 0x7E) out.append(QLatin1Char(char(ch)));
        else if (ch == '\r') out.append(QStringLiteral("\\r"));
        else if (ch == '\n') out.append(QStringLiteral("\\n"));
        else if (ch == '\t') out.append(QStringLiteral("\\t"));
        else out.append(QLatin1Char('.'));
    };

    quint64 collected = 0;
    if (!m_hasRx) {
        std::vector<CompactSerialFrame> buf(static_cast<size_t>(limit));
        const quint64 got = readFrames(p.firstFrameIdx, limit, buf.data());
        for (quint64 i = 0; i < got; ++i) {
            appendAsc(buf[size_t(i)].value);
            ++collected;
        }
    } else {
        const quint64 totalF = frameCount();
        quint64 cursor = p.firstFrameIdx;
        std::vector<CompactSerialFrame> chunk(256);
        while (collected < limit && cursor < totalF) {
            const quint64 got = readFrames(cursor, std::min<quint64>(256, totalF - cursor), chunk.data());
            if (got == 0) break;
            bool pastEnd = false;
            for (quint64 i = 0; i < got && collected < limit; ++i) {
                const auto &f = chunk[size_t(i)];
                if (f.startSample > p.endSample) { pastEnd = true; break; }
                if (f.busId != p.busId) continue;
                appendAsc(f.value);
                ++collected;
            }
            if (pastEnd) break;
            cursor += got;
        }
    }
    if (p.frameCount > collected)
        out.append(QStringLiteral("..."));
    return out;
}

// ============================================================================
// SpiDecodeStore
// ============================================================================

SpiDecodeStore::SpiDecodeStore()
    : m_words(sizeof(CompactSpiWord))
    , m_txs(sizeof(CompactSpiTransaction))
{
}

SpiDecodeStore::~SpiDecodeStore()
{
    m_words.closeAll();
    m_txs.closeAll();
    if (m_cacheKey.startsWith(QLatin1String("ephem_")) && !m_basePath.isEmpty()) {
        QFile::remove(m_basePath + QStringLiteral(".spiwords"));
        QFile::remove(m_basePath + QStringLiteral(".spitxs"));
        QFile::remove(m_basePath + QStringLiteral(".spierrb"));
        QFile::remove(m_basePath + QStringLiteral(".meta"));
    }
}

bool SpiDecodeStore::beginStreaming(const QString &cacheKey,
                                    double sampleRate,
                                    double baseTimeMs,
                                    int wordBits,
                                    bool hasMosi,
                                    bool hasMiso,
                                    bool hasCs)
{
    m_cacheKey = cacheKey;
    m_basePath = storeBasePath(cacheKey);
    m_sampleRate = sampleRate > 0.0 ? sampleRate : 1000000.0;
    m_baseTimeMs = baseTimeMs;
    m_wordBits = qBound(4, wordBits, 32);
    m_hasMosi = hasMosi;
    m_hasMiso = hasMiso;
    m_hasCs = hasCs;
    m_elapsedMs = 0.0;
    m_errorWords.store(0, std::memory_order_relaxed);
    m_errorTxs.store(0, std::memory_order_relaxed);
    m_scannedSamples.store(0, std::memory_order_relaxed);
    m_skippedIdleSamples.store(0, std::memory_order_relaxed);
    m_totalSamples.store(0, std::memory_order_relaxed);
    m_complete.store(false, std::memory_order_release);
    m_streaming.store(true, std::memory_order_release);

    {
        QMutexLocker lk(&m_metaMutex);
        m_measuredSclkHz = 0.0;
        m_samplesPerSclk = 0.0;
        m_maxWordDurationMs = 0.0;
        m_summaryNote.clear();
        m_txErrBitmap.clear();
    }

    QFile::remove(m_basePath + QStringLiteral(".meta"));
    if (!m_words.openForWrite(m_basePath + QStringLiteral(".spiwords")))
        return false;
    if (!m_txs.openForWrite(m_basePath + QStringLiteral(".spitxs")))
        return false;
    return true;
}

bool SpiDecodeStore::appendWords(const CompactSpiWord *words, quint64 count)
{
    if (!words || count == 0) return true;
    quint64 errs = 0;
    for (quint64 i = 0; i < count; ++i) {
        if (words[i].hasError()) ++errs;
    }
    if (!m_words.appendBatch(words, count)) return false;
    if (errs) m_errorWords.fetch_add(errs, std::memory_order_relaxed);
    return true;
}

bool SpiDecodeStore::appendTransactions(const CompactSpiTransaction *txs, quint64 count)
{
    if (!txs || count == 0) return true;
    const quint64 baseIdx = m_txs.writtenCount();
    quint64 errs = 0;
    for (quint64 i = 0; i < count; ++i) {
        if (txs[i].hasError()) ++errs;
    }
    if (!m_txs.appendBatch(txs, count)) return false;
    if (errs) {
        m_errorTxs.fetch_add(errs, std::memory_order_relaxed);
        QMutexLocker lk(&m_metaMutex);
        for (quint64 i = 0; i < count; ++i) {
            if (txs[i].hasError())
                setErrBit(m_txErrBitmap, baseIdx + i, kErrBlockShift);
        }
    }
    return true;
}

void SpiDecodeStore::updateSignalMeta(double measuredSclkHz, double samplesPerSclk, double maxWordDurationMs)
{
    QMutexLocker lk(&m_metaMutex);
    m_measuredSclkHz = measuredSclkHz;
    m_samplesPerSclk = samplesPerSclk;
    m_maxWordDurationMs = qMax(m_maxWordDurationMs, maxWordDurationMs);
}

void SpiDecodeStore::flushProgress(quint64 scannedSamples, quint64 skippedIdleSamples, quint64 totalSamples)
{
    m_words.flushWriter();
    m_txs.flushWriter();
    m_scannedSamples.store(scannedSamples, std::memory_order_relaxed);
    m_skippedIdleSamples.store(skippedIdleSamples, std::memory_order_relaxed);
    m_totalSamples.store(totalSamples, std::memory_order_release);
}

bool SpiDecodeStore::finalizeAndPersist(const QString &summaryNote, double elapsedMs)
{
    m_words.closeWriter();
    m_txs.closeWriter();
    m_elapsedMs = elapsedMs;
    double sclkHz = 0.0, sps = 0.0, maxDur = 0.0;
    std::vector<quint8> bmCopy;
    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote = summaryNote;
        sclkHz = m_measuredSclkHz;
        sps = m_samplesPerSclk;
        maxDur = m_maxWordDurationMs;
        bmCopy = m_txErrBitmap;
    }
    m_streaming.store(false, std::memory_order_release);
    m_complete.store(true, std::memory_order_release);

    if (!bmCopy.empty())
        writeBinaryFileAtomic(m_basePath + QStringLiteral(".spierrb"), bmCopy.data(), bmCopy.size());

    QJsonObject obj;
    obj.insert(QStringLiteral("version"), kWddecMetaVersion);
    obj.insert(QStringLiteral("bus"), QStringLiteral("spi"));
    obj.insert(QStringLiteral("complete"), true);
    obj.insert(QStringLiteral("sample_rate"), m_sampleRate);
    obj.insert(QStringLiteral("base_time_ms"), m_baseTimeMs);
    obj.insert(QStringLiteral("word_bits"), m_wordBits);
    obj.insert(QStringLiteral("has_mosi"), m_hasMosi);
    obj.insert(QStringLiteral("has_miso"), m_hasMiso);
    obj.insert(QStringLiteral("has_cs"), m_hasCs);
    obj.insert(QStringLiteral("measured_sclk_hz"), sclkHz);
    obj.insert(QStringLiteral("samples_per_sclk"), sps);
    obj.insert(QStringLiteral("max_word_duration_ms"), maxDur);
    obj.insert(QStringLiteral("word_count"), QString::number(m_words.publishedCount()));
    obj.insert(QStringLiteral("tx_count"), QString::number(m_txs.publishedCount()));
    obj.insert(QStringLiteral("error_words"), QString::number(m_errorWords.load()));
    obj.insert(QStringLiteral("error_txs"), QString::number(m_errorTxs.load()));
    obj.insert(QStringLiteral("skipped_idle_samples"), QString::number(m_skippedIdleSamples.load()));
    obj.insert(QStringLiteral("total_samples"), QString::number(m_totalSamples.load()));
    obj.insert(QStringLiteral("elapsed_ms"), elapsedMs);
    obj.insert(QStringLiteral("summary_note"), summaryNote);

    const QByteArray raw = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    const bool ok = writeBinaryFileAtomic(m_basePath + QStringLiteral(".meta"), raw.constData(), size_t(raw.size()));
    ProtocolDecodeCache::pruneDiskCache(m_cacheKey);
    return ok;
}

void SpiDecodeStore::markPartialFinished(const QString &summaryNote, double elapsedMs)
{
    m_words.closeWriter();
    m_txs.closeWriter();
    m_elapsedMs = elapsedMs;
    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote = summaryNote;
    }
    m_streaming.store(false, std::memory_order_release);
    m_complete.store(false, std::memory_order_release);
}

std::shared_ptr<SpiDecodeStore> SpiDecodeStore::tryOpenCached(const QString &cacheKey,
                                                              double expectedBaseTimeMs)
{
    if (cacheKey.isEmpty()) return {};
    const QString basePath = storeBasePath(cacheKey);
    QFile mf(basePath + QStringLiteral(".meta"));
    if (!mf.open(QIODevice::ReadOnly) || mf.size() <= 0 || mf.size() > 65536)
        return {};
    const QJsonObject obj = QJsonDocument::fromJson(mf.readAll()).object();
    if (obj.value(QStringLiteral("version")).toInt() != kWddecMetaVersion ||
        obj.value(QStringLiteral("bus")).toString() != QLatin1String("spi") ||
        !obj.value(QStringLiteral("complete")).toBool())
        return {};

    const quint64 wordCount = obj.value(QStringLiteral("word_count")).toString().toULongLong();
    const quint64 txCount = obj.value(QStringLiteral("tx_count")).toString().toULongLong();
    const QString wordsPath = basePath + QStringLiteral(".spiwords");
    const QString txsPath = basePath + QStringLiteral(".spitxs");
    const QFileInfo fiWords(wordsPath);
    const QFileInfo fiTxs(txsPath);
    if (!fiWords.exists() || !fiTxs.exists() ||
        quint64(fiWords.size()) != wordCount * sizeof(CompactSpiWord) ||
        quint64(fiTxs.size()) != txCount * sizeof(CompactSpiTransaction))
        return {};

    auto store = std::make_shared<SpiDecodeStore>();
    store->m_cacheKey = cacheKey;
    store->m_basePath = basePath;
    store->m_sampleRate = obj.value(QStringLiteral("sample_rate")).toDouble(1000000.0);
    store->m_baseTimeMs = expectedBaseTimeMs;
    store->m_wordBits = obj.value(QStringLiteral("word_bits")).toInt(8);
    store->m_hasMosi = obj.value(QStringLiteral("has_mosi")).toBool(true);
    store->m_hasMiso = obj.value(QStringLiteral("has_miso")).toBool(true);
    store->m_hasCs = obj.value(QStringLiteral("has_cs")).toBool(true);
    store->m_measuredSclkHz = obj.value(QStringLiteral("measured_sclk_hz")).toDouble(0.0);
    store->m_samplesPerSclk = obj.value(QStringLiteral("samples_per_sclk")).toDouble(0.0);
    store->m_maxWordDurationMs = obj.value(QStringLiteral("max_word_duration_ms")).toDouble(0.0);
    store->m_elapsedMs = obj.value(QStringLiteral("elapsed_ms")).toDouble(0.0);
    store->m_summaryNote = obj.value(QStringLiteral("summary_note")).toString();
    store->m_errorWords.store(obj.value(QStringLiteral("error_words")).toString().toULongLong(),
                              std::memory_order_relaxed);
    store->m_errorTxs.store(obj.value(QStringLiteral("error_txs")).toString().toULongLong(),
                            std::memory_order_relaxed);
    store->m_skippedIdleSamples.store(obj.value(QStringLiteral("skipped_idle_samples")).toString().toULongLong(),
                                      std::memory_order_relaxed);
    store->m_totalSamples.store(obj.value(QStringLiteral("total_samples")).toString().toULongLong(),
                                std::memory_order_relaxed);

    if (!store->m_words.openForReadOnly(wordsPath, wordCount) ||
        !store->m_txs.openForReadOnly(txsPath, txCount))
        return {};

    QFile bmFile(basePath + QStringLiteral(".spierrb"));
    if (bmFile.open(QIODevice::ReadOnly) && bmFile.size() > 0 && bmFile.size() <= 16 * 1024 * 1024) {
        const QByteArray bm = bmFile.readAll();
        store->m_txErrBitmap.assign(reinterpret_cast<const quint8 *>(bm.constData()),
                                    reinterpret_cast<const quint8 *>(bm.constData()) + bm.size());
    }
    store->m_complete.store(true, std::memory_order_release);
    store->m_streaming.store(false, std::memory_order_release);
    return store;
}

double SpiDecodeStore::measuredSclkHz() const
{
    QMutexLocker lk(&m_metaMutex);
    return m_measuredSclkHz;
}

double SpiDecodeStore::samplesPerSclk() const
{
    QMutexLocker lk(&m_metaMutex);
    return m_samplesPerSclk;
}

double SpiDecodeStore::maxWordDurationMs() const
{
    QMutexLocker lk(&m_metaMutex);
    return m_maxWordDurationMs;
}

QString SpiDecodeStore::summaryNote() const
{
    QMutexLocker lk(&m_metaMutex);
    return m_summaryNote;
}

bool SpiDecodeStore::readWord(quint64 idx, CompactSpiWord &out) const
{
    return m_words.readOne(idx, &out);
}

quint64 SpiDecodeStore::readWords(quint64 firstIdx, quint64 count, CompactSpiWord *out) const
{
    return m_words.readRange(firstIdx, count, out);
}

bool SpiDecodeStore::readTransaction(quint64 idx, CompactSpiTransaction &out) const
{
    return m_txs.readOne(idx, &out);
}

quint64 SpiDecodeStore::lowerBoundWordByTime(double timeMs) const
{
    const quint64 n = wordCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactSpiWord w{};
        if (!readWord(mid, w)) break;
        if (sampleToMs(w.startSample) < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

quint64 SpiDecodeStore::lowerBoundTxByEndTime(double timeMs) const
{
    const quint64 n = transactionCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactSpiTransaction tx{};
        if (!readTransaction(mid, tx)) break;
        if (sampleToMs(tx.endSample) < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

quint64 SpiDecodeStore::lowerBoundTxByFirstWord(quint64 wordIdx) const
{
    const quint64 n = transactionCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactSpiTransaction tx{};
        if (!readTransaction(mid, tx)) break;
        if (tx.firstWordIdx <= wordIdx) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool SpiDecodeStore::anyTxErrorInRange(quint64 loTx, quint64 hiTx) const
{
    QMutexLocker lk(&m_metaMutex);
    return queryErrBitRange(m_txErrBitmap, loTx, hiTx, kErrBlockShift);
}

QString SpiDecodeStore::formatTxHex(quint64 txIdx, bool isMosi, int maxWords) const
{
    CompactSpiTransaction tx{};
    if (!readTransaction(txIdx, tx) || tx.wordCount == 0) return QString();
    const quint64 limit = (maxWords > 0) ? std::min<quint64>(tx.wordCount, quint64(maxWords))
                                         : quint64(tx.wordCount);
    std::vector<CompactSpiWord> buf(static_cast<size_t>(limit));
    const quint64 got = readWords(tx.firstWordIdx, limit, buf.data());
    QString out;
    out.reserve(int(got) * ((m_wordBits + 3) / 4 + 1) + 12);
    for (quint64 i = 0; i < got; ++i) {
        const auto &w = buf[size_t(i)];
        const int bits = (w.bitCount > 0) ? int(w.bitCount) : m_wordBits;
        appendHex32(out, isMosi ? w.mosiValue : w.misoValue, bits);
    }
    if (tx.wordCount > got)
        out.append(QStringLiteral(" ...(+%1)").arg(tx.wordCount - got));
    return out;
}

QString SpiDecodeStore::formatTxAscii(quint64 txIdx, bool isMosi, int maxWords) const
{
    CompactSpiTransaction tx{};
    if (!readTransaction(txIdx, tx) || tx.wordCount == 0) return QString();
    const quint64 limit = (maxWords > 0) ? std::min<quint64>(tx.wordCount, quint64(maxWords))
                                         : quint64(tx.wordCount);
    std::vector<CompactSpiWord> buf(static_cast<size_t>(limit));
    const quint64 got = readWords(tx.firstWordIdx, limit, buf.data());
    QString out;
    out.reserve(int(got) * 2 + 12);
    for (quint64 i = 0; i < got; ++i) {
        const auto &w = buf[size_t(i)];
        const int bits = (w.bitCount > 0) ? int(w.bitCount) : m_wordBits;
        appendAscii32(out, isMosi ? w.mosiValue : w.misoValue, bits);
    }
    if (tx.wordCount > got)
        out.append(QStringLiteral("..."));
    return out;
}

// ============================================================================
// BusDecodeStore（通用四总线 I²C / CAN / ARINC 429 / MIL-STD-1553B 外存分页存储）
// ============================================================================

BusDecodeStore::BusDecodeStore()
    : m_frames(sizeof(CompactBusFrame))
{
}

BusDecodeStore::~BusDecodeStore()
{
    m_frames.closeAll();
    if (m_cacheKey.startsWith(QLatin1String("ephem_")) && !m_basePath.isEmpty()) {
        QFile::remove(m_basePath + QStringLiteral(".bframes"));
        QFile::remove(m_basePath + QStringLiteral(".berrb"));
        QFile::remove(m_basePath + QStringLiteral(".meta"));
    }
}

bool BusDecodeStore::beginStreaming(const QString &cacheKey,
                                    int busKind,
                                    double sampleRate,
                                    double baseTimeMs,
                                    int radix,
                                    quint32 formatFlags,
                                    const QString &dbcPath)
{
    m_cacheKey = cacheKey;
    m_basePath = storeBasePath(cacheKey);
    m_busKind = busKind;
    m_sampleRate = sampleRate > 0.0 ? sampleRate : 1000000.0;
    m_baseTimeMs = baseTimeMs;
    m_radix = radix;
    m_formatFlags = formatFlags;
    m_dbcPath = dbcPath;
    m_elapsedMs = 0.0;
    m_errorFrames.store(0, std::memory_order_relaxed);
    m_scannedSamples.store(0, std::memory_order_relaxed);
    m_skippedIdleSamples.store(0, std::memory_order_relaxed);
    m_totalSamples.store(0, std::memory_order_relaxed);
    m_complete.store(false, std::memory_order_release);
    m_streaming.store(true, std::memory_order_release);

    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote.clear();
        m_errBitmap.clear();
    }

    QFile::remove(m_basePath + QStringLiteral(".meta"));
    return m_frames.openForWrite(m_basePath + QStringLiteral(".bframes"));
}

bool BusDecodeStore::appendFrames(const CompactBusFrame *frames, quint64 count)
{
    if (!frames || count == 0) return true;
    const quint64 baseIdx = m_frames.writtenCount();
    quint64 errs = 0;
    for (quint64 i = 0; i < count; ++i) {
        if (frames[i].hasError()) ++errs;
    }
    if (!m_frames.appendBatch(frames, count)) return false;
    if (errs) {
        m_errorFrames.fetch_add(errs, std::memory_order_relaxed);
        QMutexLocker lk(&m_metaMutex);
        for (quint64 i = 0; i < count; ++i) {
            if (frames[i].hasError())
                setErrBit(m_errBitmap, baseIdx + i, kErrBlockShift);
        }
    }
    return true;
}

void BusDecodeStore::flushProgress(quint64 scannedSamples, quint64 skippedIdleSamples, quint64 totalSamples)
{
    m_frames.flushWriter();
    m_scannedSamples.store(scannedSamples, std::memory_order_relaxed);
    m_skippedIdleSamples.store(skippedIdleSamples, std::memory_order_relaxed);
    m_totalSamples.store(totalSamples, std::memory_order_release);
}

bool BusDecodeStore::finalizeAndPersist(const QString &summaryNote, double elapsedMs)
{
    m_frames.closeWriter();
    m_elapsedMs = elapsedMs;
    std::vector<quint8> bmCopy;
    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote = summaryNote;
        bmCopy = m_errBitmap;
    }
    m_streaming.store(false, std::memory_order_release);
    m_complete.store(true, std::memory_order_release);

    if (!bmCopy.empty())
        writeBinaryFileAtomic(m_basePath + QStringLiteral(".berrb"), bmCopy.data(), bmCopy.size());

    QJsonObject obj;
    obj.insert(QStringLiteral("version"), kWddecMetaVersion);
    obj.insert(QStringLiteral("bus"), QStringLiteral("generic_bus"));
    obj.insert(QStringLiteral("bus_kind"), m_busKind);
    obj.insert(QStringLiteral("complete"), true);
    obj.insert(QStringLiteral("sample_rate"), m_sampleRate);
    obj.insert(QStringLiteral("base_time_ms"), m_baseTimeMs);
    obj.insert(QStringLiteral("radix"), m_radix);
    obj.insert(QStringLiteral("format_flags"), qint64(m_formatFlags));
    obj.insert(QStringLiteral("dbc_path"), m_dbcPath);
    obj.insert(QStringLiteral("frame_count"), QString::number(m_frames.publishedCount()));
    obj.insert(QStringLiteral("error_frames"), QString::number(m_errorFrames.load()));
    obj.insert(QStringLiteral("skipped_idle_samples"), QString::number(m_skippedIdleSamples.load()));
    obj.insert(QStringLiteral("total_samples"), QString::number(m_totalSamples.load()));
    obj.insert(QStringLiteral("elapsed_ms"), elapsedMs);
    obj.insert(QStringLiteral("summary_note"), summaryNote);

    const QByteArray raw = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    const bool ok = writeBinaryFileAtomic(m_basePath + QStringLiteral(".meta"), raw.constData(), size_t(raw.size()));
    ProtocolDecodeCache::pruneDiskCache(m_cacheKey);
    return ok;
}

void BusDecodeStore::markPartialFinished(const QString &summaryNote, double elapsedMs)
{
    m_frames.closeWriter();
    m_elapsedMs = elapsedMs;
    {
        QMutexLocker lk(&m_metaMutex);
        m_summaryNote = summaryNote;
    }
    m_streaming.store(false, std::memory_order_release);
    m_complete.store(false, std::memory_order_release);
}

std::shared_ptr<BusDecodeStore> BusDecodeStore::tryOpenCached(const QString &cacheKey,
                                                              int expectedBusKind,
                                                              double expectedBaseTimeMs)
{
    if (cacheKey.isEmpty()) return {};
    const QString basePath = storeBasePath(cacheKey);
    QFile mf(basePath + QStringLiteral(".meta"));
    if (!mf.open(QIODevice::ReadOnly) || mf.size() <= 0 || mf.size() > 65536)
        return {};
    const QJsonObject obj = QJsonDocument::fromJson(mf.readAll()).object();
    if (obj.value(QStringLiteral("version")).toInt() != kWddecMetaVersion ||
        obj.value(QStringLiteral("bus")).toString() != QLatin1String("generic_bus") ||
        obj.value(QStringLiteral("bus_kind")).toInt() != expectedBusKind ||
        !obj.value(QStringLiteral("complete")).toBool())
        return {};

    const quint64 fCnt = obj.value(QStringLiteral("frame_count")).toString().toULongLong();
    const QFileInfo bfi(basePath + QStringLiteral(".bframes"));
    if (fCnt > 0 && (!bfi.exists() || quint64(bfi.size()) < fCnt * sizeof(CompactBusFrame)))
        return {};

    auto st = std::make_shared<BusDecodeStore>();
    st->m_cacheKey = cacheKey;
    st->m_basePath = basePath;
    st->m_busKind = expectedBusKind;
    st->m_sampleRate = obj.value(QStringLiteral("sample_rate")).toDouble(1000000.0);
    st->m_baseTimeMs = expectedBaseTimeMs;
    st->m_radix = obj.value(QStringLiteral("radix")).toInt(0);
    st->m_formatFlags = quint32(obj.value(QStringLiteral("format_flags")).toDouble(0.0));
    st->m_dbcPath = obj.value(QStringLiteral("dbc_path")).toString();
    st->m_elapsedMs = obj.value(QStringLiteral("elapsed_ms")).toDouble(0.0);
    st->m_summaryNote = obj.value(QStringLiteral("summary_note")).toString();
    st->m_errorFrames.store(obj.value(QStringLiteral("error_frames")).toString().toULongLong(), std::memory_order_relaxed);
    st->m_skippedIdleSamples.store(obj.value(QStringLiteral("skipped_idle_samples")).toString().toULongLong(), std::memory_order_relaxed);
    st->m_totalSamples.store(obj.value(QStringLiteral("total_samples")).toString().toULongLong(), std::memory_order_relaxed);
    st->m_scannedSamples.store(st->m_totalSamples.load(), std::memory_order_relaxed);

    QFile ef(basePath + QStringLiteral(".berrb"));
    if (ef.open(QIODevice::ReadOnly) && ef.size() > 0 && ef.size() <= 16 * 1024 * 1024) {
        const QByteArray eb = ef.readAll();
        st->m_errBitmap.assign(reinterpret_cast<const quint8 *>(eb.constData()),
                               reinterpret_cast<const quint8 *>(eb.constData()) + eb.size());
    }
    if (fCnt > 0 && !st->m_frames.openForReadOnly(basePath + QStringLiteral(".bframes"), fCnt))
        return {};

    st->m_streaming.store(false, std::memory_order_release);
    st->m_complete.store(true, std::memory_order_release);
    return st;
}

QString BusDecodeStore::summaryNote() const
{
    QMutexLocker lk(&m_metaMutex);
    return m_summaryNote;
}

bool BusDecodeStore::readFrame(quint64 idx, CompactBusFrame &out) const
{
    return m_frames.readOne(idx, &out);
}

quint64 BusDecodeStore::readFrames(quint64 firstIdx, quint64 count, CompactBusFrame *out) const
{
    return m_frames.readRange(firstIdx, count, out);
}

quint64 BusDecodeStore::lowerBoundFrameByTime(double timeMs) const
{
    const quint64 n = frameCount();
    if (n == 0) return 0;
    quint64 lo = 0, hi = n;
    while (lo < hi) {
        const quint64 mid = lo + ((hi - lo) >> 1);
        CompactBusFrame cf{};
        if (!readFrame(mid, cf)) break;
        if (sampleToMs(cf.startSample) < timeMs) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool BusDecodeStore::anyErrorInRange(quint64 loIdx, quint64 hiIdx) const
{
    QMutexLocker lk(&m_metaMutex);
    return queryErrBitRange(m_errBitmap, loIdx, hiIdx, kErrBlockShift);
}
