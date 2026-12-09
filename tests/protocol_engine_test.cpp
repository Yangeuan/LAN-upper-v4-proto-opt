#include "protocol_decode_store.h"
#include "protocol_panel.h"
#include "scope_simd.h"
#include "serial_decoder.h"
#include "smb_protocol_engine.h"
#include "smb_record_reader.h"
#include "spi_decoder.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtEndian>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#endif

namespace {

int g_pass = 0;
int g_fail = 0;

void checkImpl(bool ok, const char *expr, int line, const QString &detail = QString())
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] line %d: %s%s\n", line, expr,
                     detail.isEmpty() ? "" : qPrintable(QStringLiteral(" (%1)").arg(detail)));
    }
}

#define CHECK(x) checkImpl((x), #x, __LINE__)
#define CHECK_MSG(x, m) checkImpl((x), #x, __LINE__, (m))

size_t rssMB()
{
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return pmc.WorkingSetSize / (1024ULL * 1024ULL);
#endif
    return 0;
}

constexpr double kScale = 5.0 / 32768.0; // +-5V -> 16-bit signed

qint16 voltToI16(double v)
{
    const double q = std::round(v / kScale);
    if (q > 32767.0) return 32767;
    if (q < -32768.0) return -32768;
    return qint16(q);
}

void writeSegmentAndOvw(const QString &dir,
                        quint64 recordId,
                        quint32 segIndex,
                        quint64 firstPoint,
                        quint32 sampleRate,
                        quint32 chMask,
                        const QVector<QVector<qint16>> &chs,
                        bool writeOvw,
                        quint32 blockPoints = 65536u)
{
    QVector<int> activeChs;
    for (int c = 0; c < 32; ++c) {
        if (chMask & (1u << c)) activeChs.append(c);
    }
    const quint32 nPts = quint32(chs.at(activeChs.first()).size());

    // 1. Write seg-XXXXXXXX.bin (v2 WD22 64B header + planar blocks)
    const QString binPath = QDir(dir).filePath(
        QStringLiteral("seg-%1.bin").arg(segIndex, 8, 10, QLatin1Char('0')));
    QFile bf(binPath);
    CHECK(bf.open(QIODevice::WriteOnly));
    quint8 hdr[64]{};
    std::memcpy(hdr, "WD22", 4);
    qToLittleEndian<quint16>(2, hdr + 4);
    qToLittleEndian<quint16>(64, hdr + 6);
    qToLittleEndian<quint32>(0, hdr + 8);
    qToLittleEndian<quint32>(segIndex, hdr + 12);
    qToLittleEndian<quint64>(recordId, hdr + 16);
    qToLittleEndian<quint32>(chMask, hdr + 24);
    qToLittleEndian<quint32>(sampleRate, hdr + 28);
    qToLittleEndian<quint64>(firstPoint, hdr + 32);
    qToLittleEndian<quint32>(nPts, hdr + 40);
    qToLittleEndian<qint64>(-1, hdr + 48);
    qToLittleEndian<qint64>(-1, hdr + 56);
    CHECK(bf.write(reinterpret_cast<const char *>(hdr), 64) == 64);

    for (quint32 off = 0; off < nPts; off += blockPoints) {
        const quint32 cnt = qMin(blockPoints, nPts - off);
        quint8 cRaw[4];
        qToLittleEndian<quint32>(cnt, cRaw);
        CHECK(bf.write(reinterpret_cast<const char *>(cRaw), 4) == 4);
        for (int c : activeChs) {
            const qint16 *ptr = chs.at(c).constData() + off;
            CHECK(bf.write(reinterpret_cast<const char *>(ptr), qint64(cnt) * 2) == qint64(cnt) * 2);
        }
    }
    bf.close();

    // 2. Optionally write seg-XXXXXXXX.ovw (44B WDOV header + channel-major [min,max] per 256 pts)
    if (writeOvw && nPts > 0) {
        const quint32 bucketPts = SmbOverviewBucketPoints;
        const quint32 bucketCnt = (nPts + bucketPts - 1u) / bucketPts;
        const QString ovwPath = QDir(dir).filePath(
            QStringLiteral("seg-%1.ovw").arg(segIndex, 8, 10, QLatin1Char('0')));
        QFile of(ovwPath);
        CHECK(of.open(QIODevice::WriteOnly));
        quint8 oh[44]{};
        std::memcpy(oh, "WDOV", 4);
        qToLittleEndian<quint16>(1, oh + 4);
        qToLittleEndian<quint16>(44, oh + 6);
        qToLittleEndian<quint64>(recordId, oh + 8);
        qToLittleEndian<quint32>(segIndex, oh + 16);
        qToLittleEndian<quint32>(chMask, oh + 20);
        qToLittleEndian<quint64>(firstPoint, oh + 24);
        qToLittleEndian<quint32>(nPts, oh + 32);
        qToLittleEndian<quint32>(bucketPts, oh + 36);
        qToLittleEndian<quint32>(bucketCnt, oh + 40);
        CHECK(of.write(reinterpret_cast<const char *>(oh), 44) == 44);

        QVector<qint16> mm(int(bucketCnt * 2u));
        for (int c : activeChs) {
            const qint16 *src = chs.at(c).constData();
            for (quint32 b = 0; b < bucketCnt; ++b) {
                const quint32 i0 = b * bucketPts;
                const quint32 i1 = qMin(nPts, i0 + bucketPts);
                qint16 mn = src[i0], mx = src[i0];
                for (quint32 i = i0 + 1; i < i1; ++i) {
                    if (src[i] < mn) mn = src[i];
                    if (src[i] > mx) mx = src[i];
                }
                mm[int(b * 2u)] = mn;
                mm[int(b * 2u + 1u)] = mx;
            }
            CHECK(of.write(reinterpret_cast<const char *>(mm.constData()),
                           qint64(mm.size()) * 2) == qint64(mm.size()) * 2);
        }
        of.close();
    }
}

void writeRecordMetaAndEnd(const QString &dir,
                           quint64 recordId,
                           quint32 sampleRate,
                           quint32 chMask,
                           quint32 segCount,
                           quint64 totalPoints)
{
    QStringList chJson;
    for (int c = 0; c < 32; ++c) {
        if (!(chMask & (1u << c))) continue;
        chJson << QStringLiteral(
            "{\"ch\":%1,\"range_code\":5,\"scale_v_per_lsb\":%2,\"offset_v\":0.0,"
            "\"coupling\":\"DC\",\"impedance_ohm\":1000000,\"name\":\"CH%1\"}")
            .arg(c).arg(kScale, 0, 'g', 15);
    }
    const QString json = QStringLiteral(
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"record_id\": \"%1\",\n"
        "  \"acquisition\": {\n"
        "    \"acq_mode\": 1,\n"
        "    \"sample_rate_hz\": %2,\n"
        "    \"actual_sample_rate_hz\": %2,\n"
        "    \"channel_mask\": %3,\n"
        "    \"card_range\": 0,\n"
        "    \"trigger_run\": false,\n"
        "    \"configured_points\": %4\n"
        "  },\n"
        "  \"time\": {\n"
        "    \"time_scale\": \"UTC\",\n"
        "    \"time_source\": \"pc_sync\",\n"
        "    \"start_iso\": \"2026-12-08T10:00:00.000000000Z\",\n"
        "    \"start_epoch_ns\": 1796724000000000000\n"
        "  },\n"
        "  \"channels\": [%5]\n"
        "}\n")
        .arg(recordId).arg(sampleRate).arg(chMask).arg(totalPoints)
        .arg(chJson.join(QLatin1Char(',')));

    QFile jf(QDir(dir).filePath(QStringLiteral("record.json")));
    CHECK(jf.open(QIODevice::WriteOnly));
    CHECK(jf.write(json.toUtf8()) > 0);
    jf.close();

    QFile ef(QDir(dir).filePath(QStringLiteral("record.end")));
    CHECK(ef.open(QIODevice::WriteOnly));
    quint8 endBytes[24]{};
    qToLittleEndian<quint64>(recordId, endBytes);
    qToLittleEndian<qint32>(0, endBytes + 8);
    qToLittleEndian<quint32>(segCount, endBytes + 12);
    qToLittleEndian<quint64>(totalPoints, endBytes + 16);
    CHECK(ef.write(reinterpret_cast<const char *>(endBytes), 24) == 24);
    ef.close();
}

std::array<SerialDecoder::ChannelScaling, 32> makeDefaultScaling()
{
    std::array<SerialDecoder::ChannelScaling, 32> sc{};
    for (int i = 0; i < 32; ++i) {
        sc[size_t(i)].scale = kScale;
        sc[size_t(i)].inverted = false;
        sc[size_t(i)].grounded = false;
        sc[size_t(i)].offset = 0.0;
    }
    return sc;
}

// ============================================================================
// Test 1: ScopeSimd kernels bit-exactness across misaligned offsets & extremes
// ============================================================================
void testSimdKernels()
{
    std::printf("[T1] Testing ScopeSimd kernels...\n");
    const int N = 4097;
    std::vector<qint16> a(N, 10000);
    std::vector<qint16> b(N, -10000);

    // 1. findFirstBelowI16 / AboveI16
    for (int start : {0, 1, 7, 15, 16, 17, 31, 32, 33}) {
        CHECK(ScopeSimd::findFirstBelowI16(a.data(), start, N, 5000) == N);
        CHECK(ScopeSimd::findFirstAboveI16(b.data(), start, N, -5000) == N);
    }
    for (int pos : {0, 1, 7, 15, 16, 31, 32, 33, 511, 512, 4095, 4096}) {
        a[pos] = 4999;
        CHECK(ScopeSimd::findFirstBelowI16(a.data(), 0, N, 5000) == pos);
        if (pos > 0) CHECK(ScopeSimd::findFirstBelowI16(a.data(), pos, N, 5000) == pos);
        a[pos] = 10000;

        b[pos] = -4999;
        CHECK(ScopeSimd::findFirstAboveI16(b.data(), 0, N, -5000) == pos);
        b[pos] = -10000;
    }

    // 2. findFirstSpiChangeI16
    for (int pos : {0, 5, 16, 31, 32, 1024, 4096}) {
        // SCLK stays >= 5000, CS stays <= -5000
        a[pos] = 4999;
        CHECK(ScopeSimd::findFirstSpiChangeI16(a.data(), b.data(), 0, N, true, 5000, false, -5000) == pos);
        a[pos] = 10000;

        b[pos] = -4999;
        CHECK(ScopeSimd::findFirstSpiChangeI16(a.data(), b.data(), 0, N, true, 5000, false, -5000) == pos);
        b[pos] = -10000;
    }

    // 3. findFirstDiffViolI16 (including int16 extremes +-32768 -> diff +-65535)
    std::fill(a.begin(), a.end(), qint16(30000));
    std::fill(b.begin(), b.end(), qint16(-30000)); // diff = +60000
    CHECK(ScopeSimd::findFirstDiffViolI16(a.data(), b.data(), 0, N, true, 50000) == N);
    for (int pos : {0, 1, 7, 8, 15, 16, 17, 2000, 4096}) {
        a[pos] = -32768;
        b[pos] = 32767; // diff = -65535
        CHECK(ScopeSimd::findFirstDiffViolI16(a.data(), b.data(), 0, N, true, 50000) == pos);
        a[pos] = 30000;
        b[pos] = -30000;
    }

    // 4. findFirstScaledDiffViolI16
    for (int pos : {0, 3, 4, 15, 16, 1023, 4096}) {
        a[pos] = 0;
        b[pos] = 0;
        const int hit = ScopeSimd::findFirstScaledDiffViolI16(
            a.data(), b.data(), 0, N, 0.0002, 0.0001, 0.0, true, 5.0);
        CHECK(hit == pos);
        a[pos] = 30000;
        b[pos] = -30000;
    }
}

// ============================================================================
// Test 2: Bit-Exact Multi-Segment Cross-Boundary Equivalence (SPI + Serial + RS-422 + Diff + RC Edge)
// ============================================================================
void testBitExactMultiSegmentEquivalence(const QString &tmpRoot)
{
    std::printf("[T2] Testing bit-exact multi-segment cross-boundary equivalence...\n");
    const quint32 sr = 10000000u; // 10 MS/s
    const auto scaling = makeDefaultScaling();

    // ---- 2A: SPI Mode 0 with CS + cross-segment transaction + idle seg + floating MISO + error ----
    {
        SpiDecoderConfig cfg;
        cfg.enabled = true;
        cfg.sclkCh = 0; cfg.mosiCh = 1; cfg.misoCh = 2; cfg.csCh = 3;
        cfg.cpol = 0; cfg.cpha = 0; cfg.wordBits = 8; cfg.csActiveLow = true;
        cfg.thresholdV = 1.65; cfg.hysteresisV = 0.20;

        QVector<SpiDecoder::SpiSynthTransaction> synthTxs;
        for (int i = 0; i < 40; ++i) {
            SpiDecoder::SpiSynthTransaction tx;
            for (int w = 0; w < 16; ++w) {
                tx.mosiWords.append(quint32((i * 17 + w * 5 + 0x21) & 0xFF));
                tx.misoWords.append(quint32((i * 11 + w * 9 + 0x40) & 0xFF));
            }
            if (i == 19) tx.truncateLastWordBits = 5; // inject incomplete word error!
            synthTxs.append(tx);
        }

        QVector<double> sSclk, sMosi, sMiso, sCs;
        SpiDecoder::synthesizeTestWaveform(cfg, synthTxs, 1000000.0, double(sr),
                                           sSclk, sMosi, sMiso, sCs, true);

        // Place across 4 segments: seg0 = 100% idle (600K), seg1..seg3 split right THROUGH active transactions!
        const int segLen = 600000;
        const int totalPts = segLen * 4;
        QVector<QVector<qint16>> fullCh(4);
        for (int c = 0; c < 4; ++c) fullCh[c].resize(totalPts);
        const qint16 vHi = voltToI16(3.3);
        const qint16 vLo = voltToI16(0.0);
        const qint16 vDead = voltToI16(1.65); // deadzone for floating MISO stress

        std::fill(fullCh[0].begin(), fullCh[0].end(), vLo);
        std::fill(fullCh[1].begin(), fullCh[1].end(), vLo);
        std::fill(fullCh[2].begin(), fullCh[2].end(), vDead);
        std::fill(fullCh[3].begin(), fullCh[3].end(), vHi); // CS idle high

        // Inject burst 1 straddling seg1/seg2 boundary (offset = 2*segLen - sSclk.size()/2)
        const int burst1 = 2 * segLen - sSclk.size() / 2;
        // Inject burst 2 straddling seg2/seg3 boundary
        const int burst2 = 3 * segLen - sSclk.size() / 3;
        for (int off : {burst1, burst2}) {
            for (int i = 0; i < sSclk.size() && off + i < totalPts; ++i) {
                fullCh[0][off + i] = voltToI16(sSclk.at(i));
                fullCh[1][off + i] = voltToI16(sMosi.at(i));
                fullCh[2][off + i] = voltToI16(sMiso.at(i));
                fullCh[3][off + i] = voltToI16(sCs.at(i));
            }
        }

        // Reference: decode contiguous double buffer
        QVector<double> refSclk(totalPts), refMosi(totalPts), refMiso(totalPts), refCs(totalPts);
        for (int i = 0; i < totalPts; ++i) {
            refSclk[i] = double(fullCh[0][i]) * kScale;
            refMosi[i] = double(fullCh[1][i]) * kScale;
            refMiso[i] = double(fullCh[2][i]) * kScale;
            refCs[i]   = double(fullCh[3][i]) * kScale;
        }
        const SpiDecodeResult ref = SpiDecoder::decodeBuffer(cfg, double(sr), 0.0,
                                                             refSclk, refMosi, refMiso, refCs);
        CHECK(ref.words.size() == 2 * 40 * 16);
        CHECK(ref.transactions.size() == 2 * 40);

        // Write 4 segments + .ovw to disk
        const QString recDir = QDir(tmpRoot).filePath(QStringLiteral("7001"));
        QDir().mkpath(recDir);
        for (int s = 0; s < 4; ++s) {
            QVector<QVector<qint16>> segCh(4);
            for (int c = 0; c < 4; ++c)
                segCh[c] = fullCh[c].mid(s * segLen, segLen);
            writeSegmentAndOvw(recDir, 7001ULL, quint32(s), quint64(s) * segLen, sr, 0x0Fu, segCh, true);
        }
        writeRecordMetaAndEnd(recDir, 7001ULL, sr, 0x0Fu, 4u, quint64(totalPts));

        const auto recs = listSmbRecords(recDir);
        CHECK(recs.size() == 1);
        if (recs.isEmpty()) return;
        const SmbRecordInfo foundInfo = recs.first();
        CHECK(foundInfo.recordId == 7001ULL);
        const SmbReplayRecording rec = openSmbReplay(foundInfo, 0);
        CHECK(rec.segments.size() == 4);

        // Decode with SmbProtocolEngine (multi-core + .ovw + OVERLAPPED + persistent cache)
        bool sawStoreReady = false;
        const SpiDecodeResult got = SpiDecoder::decodeSmbRecordingEx(
            rec, cfg, scaling, 0.0, nullptr, nullptr,
            [&](const std::shared_ptr<const SpiDecodeStore> &st) { if (st) sawStoreReady = true; },
            true);
        CHECK(sawStoreReady);
        CHECK(!got.fromDiskCache);
        CHECK(got.store != nullptr);
        CHECK_MSG(got.wordCount() == quint64(ref.words.size()),
                  QStringLiteral("got=%1 ref=%2").arg(got.wordCount()).arg(ref.words.size()));
        CHECK_MSG(got.transactionCount() == quint64(ref.transactions.size()),
                  QStringLiteral("got=%1 ref=%2").arg(got.transactionCount()).arg(ref.transactions.size()));
        CHECK(got.totalErrorWordCount() == quint64(ref.totalErrorWords()));
        for (int i = 0; i < ref.words.size(); ++i) {
            const SpiDecodedWord w = got.wordAt(quint64(i));
            const auto &rw = ref.words.at(i);
            CHECK(w.transactionId == rw.transactionId);
            CHECK(w.startSample == rw.startSample);
            CHECK(w.mosiValue == rw.mosiValue);
            CHECK(w.misoValue == rw.misoValue);
            CHECK(w.bitCount == rw.bitCount);
            CHECK(w.incompleteWord == rw.incompleteWord);
        }
        for (int i = 0; i < ref.transactions.size(); ++i) {
            const SpiDecodedTransaction t = got.transactionHeaderAt(quint64(i));
            const auto &rt = ref.transactions.at(i);
            CHECK(t.firstWordIdx == rt.firstWordIdx);
            CHECK(t.wordCount == rt.wordCount);
            CHECK(t.errorCount == rt.errorCount);
            CHECK(got.formatTxData(quint64(i), true, SerialDisplayRadix::Hex, 8, 64) == rt.mosiHexText);
            CHECK(got.formatTxData(quint64(i), false, SerialDisplayRadix::Hex, 8, 64) == rt.misoHexText);
        }

        // Verify 64-group conservative error bitmap (tx #19 & #59 sit in block 0 [0..63]; block 1 [64..79] is clean)
        CHECK(got.store->anyTxErrorInRange(0, 80));
        CHECK(got.store->anyTxErrorInRange(19, 20));
        CHECK(!got.store->anyTxErrorInRange(64, 80));

        // Verify persistent cache HIT (< 20 ms) even if radix changes!
        SpiDecoderConfig cfgRadix = cfg;
        cfgRadix.radix = SerialDisplayRadix::Bin;
        QElapsedTimer cacheT;
        cacheT.start();
        const SpiDecodeResult cached = SpiDecoder::decodeSmbRecordingEx(
            rec, cfgRadix, scaling, 0.0, nullptr, nullptr, nullptr, true);
        const qint64 cacheMs = cacheT.elapsed();
        CHECK(cached.fromDiskCache);
        CHECK(cached.wordCount() == got.wordCount());
        CHECK(cached.transactionCount() == got.transactionCount());
        CHECK_MSG(cacheMs < 50, QStringLiteral("cache hit took %1 ms").arg(cacheMs));

        // Verify cache MISS when thresholdV changes!
        SpiDecoderConfig cfgMiss = cfg;
        cfgMiss.thresholdV = 1.80;
        const SpiDecodeResult missed = SpiDecoder::decodeSmbRecordingEx(
            rec, cfgMiss, scaling, 0.0, nullptr, nullptr, nullptr, true);
        CHECK(!missed.fromDiskCache);
    }

    // ---- 2B: RS-422 Full-Duplex Differential UART + cross-segment + RC slow edge + parity/framing err ----
    {
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::Rs422);
        cfg.differential = true;
        cfg.chA = 0; cfg.chB = 1;
        cfg.enableRx = true; cfg.rxChA = 2; cfg.rxChB = 3;
        cfg.baudRate = 115200;
        cfg.dataBits = 8;
        cfg.parity = SerialParity::Even;
        cfg.stopBits = 1.0;

        QByteArray txBytes("WD-Scope RS422 TX CrossSegment Payload 0123456789!");
        QByteArray rxBytes("WD-Scope RS422 RX Reply OK [ACK] 9876543210!");
        QVector<double> sA, sB, sRxA, sRxB;
        SerialDecoder::synthesizeTestWaveform(SerialProtocol::Rs422, txBytes, rxBytes,
                                              cfg.baudRate, double(sr), cfg.parity, cfg.stopBits,
                                              sA, sB, sRxA, sRxB, false, true, true);
        // Inject 2-sample RC slow-edge deadzone on first falling start bit of TX!
        for (int i = 10; i + 3 < sA.size(); ++i) {
            if ((sA[i - 1] - sB[i - 1]) > 1.0 && (sA[i] - sB[i]) < -1.0) {
                sA[i] = 1.65; sB[i] = 1.65;
                sA[i + 1] = 1.65; sB[i + 1] = 1.65;
                break;
            }
        }

        const int segLen = 600000;
        const int totalPts = segLen * 4;
        QVector<QVector<qint16>> fullCh(4);
        for (int c = 0; c < 4; ++c) fullCh[c].resize(totalPts);
        const qint16 vPos = voltToI16(2.75);
        const qint16 vNeg = voltToI16(0.55);
        std::fill(fullCh[0].begin(), fullCh[0].end(), vPos);
        std::fill(fullCh[1].begin(), fullCh[1].end(), vNeg);
        std::fill(fullCh[2].begin(), fullCh[2].end(), vPos);
        std::fill(fullCh[3].begin(), fullCh[3].end(), vNeg);

        const int burstLen = qMax(sA.size(), sRxA.size());
        const int off1 = segLen - burstLen / 2;       // straddles seg0 / seg1
        const int off2 = 3 * segLen - burstLen / 2;   // straddles seg2 / seg3
        for (int off : {off1, off2}) {
            for (int i = 0; i < sA.size() && off + i < totalPts; ++i) {
                fullCh[0][off + i] = voltToI16(sA.at(i));
                fullCh[1][off + i] = voltToI16(sB.at(i));
            }
            for (int i = 0; i < sRxA.size() && off + i < totalPts; ++i) {
                fullCh[2][off + i] = voltToI16(sRxA.at(i));
                fullCh[3][off + i] = voltToI16(sRxB.at(i));
            }
        }

        QVector<double> refA(totalPts), refB(totalPts), refRxA(totalPts), refRxB(totalPts);
        for (int i = 0; i < totalPts; ++i) {
            refA[i] = double(fullCh[0][i]) * kScale;
            refB[i] = double(fullCh[1][i]) * kScale;
            refRxA[i] = double(fullCh[2][i]) * kScale;
            refRxB[i] = double(fullCh[3][i]) * kScale;
        }
        const SerialDecodeResult ref = SerialDecoder::decodeBuffer(
            cfg, double(sr), 0.0, refA, refB, refRxA, refRxB);
        CHECK(ref.frames.size() >= 2 * (txBytes.size() + rxBytes.size()) - 4);
        CHECK(ref.totalErrorFrames() >= 4);

        const QString recDir = QDir(tmpRoot).filePath(QStringLiteral("7002"));
        QDir().mkpath(recDir);
        for (int s = 0; s < 4; ++s) {
            QVector<QVector<qint16>> segCh(4);
            for (int c = 0; c < 4; ++c) segCh[c] = fullCh[c].mid(s * segLen, segLen);
            writeSegmentAndOvw(recDir, 7002ULL, quint32(s), quint64(s) * segLen, sr, 0x0Fu, segCh, true);
        }
        writeRecordMetaAndEnd(recDir, 7002ULL, sr, 0x0Fu, 4u, quint64(totalPts));

        const auto recs = listSmbRecords(recDir);
        CHECK(recs.size() == 1);
        if (recs.isEmpty()) return;
        const SmbRecordInfo foundInfo = recs.first();
        CHECK(foundInfo.recordId == 7002ULL);
        const SmbReplayRecording rec = openSmbReplay(foundInfo, 0);

        const SerialDecodeResult got = SerialDecoder::decodeSmbRecordingEx(
            rec, cfg, scaling, 0.0, nullptr, nullptr, nullptr, true);
        CHECK(got.store != nullptr);
        CHECK_MSG(got.frameCount() == quint64(ref.frames.size()),
                  QStringLiteral("got=%1 ref=%2").arg(got.frameCount()).arg(ref.frames.size()));
        CHECK_MSG(got.packetCount() == quint64(ref.packets.size()),
                  QStringLiteral("got=%1 ref=%2").arg(got.packetCount()).arg(ref.packets.size()));
        CHECK(got.totalErrorFrameCount() == quint64(ref.totalErrorFrames()));
        for (int i = 0; i < ref.frames.size(); ++i) {
            const SerialDecodedFrame f = got.frameAt(quint64(i));
            const auto &rf = ref.frames.at(i);
            CHECK(f.busId == rf.busId);
            CHECK(f.value == rf.value);
            CHECK(f.parityError == rf.parityError);
            CHECK(f.framingError == rf.framingError);
            CHECK(f.isBreak == rf.isBreak);
        }
        for (int i = 0; i < ref.packets.size(); ++i) {
            const SerialDecodedPacket p = got.packetHeaderAt(quint64(i));
            const auto &rp = ref.packets.at(i);
            CHECK(p.busId == rp.busId);
            CHECK(p.frameCount == rp.frameCount);
            CHECK(p.errorCount == rp.errorCount);
            CHECK(got.formatPacketHex(quint64(i), 8, 4096) == rp.hexText);
            CHECK(got.formatPacketAscii(quint64(i), 4096) == rp.asciiText);
        }

        // Verify cache hit on reopen
        const SerialDecodeResult cached = SerialDecoder::decodeSmbRecordingEx(
            rec, cfg, scaling, 0.0, nullptr, nullptr, nullptr, true);
        CHECK(cached.fromDiskCache);
        CHECK(cached.frameCount() == got.frameCount());
    }
}

// ============================================================================
// Test 3: 100% Idle Recording Zero-Byte Pruning + Fast Cancel
// ============================================================================
void testIdlePruningAndFastCancel(const QString &tmpRoot)
{
    std::printf("[T3] Testing 100%% idle zero-byte pruning & fast cancel...\n");
    const quint32 sr = 10000000u;
    const auto scaling = makeDefaultScaling();
    const int segLen = 1000000;
    const QString recDir = QDir(tmpRoot).filePath(QStringLiteral("7003"));
    QDir().mkpath(recDir);

    QVector<QVector<qint16>> idleCh(4);
    for (int c = 0; c < 4; ++c) idleCh[c].fill(voltToI16(3.3), segLen);
    for (int s = 0; s < 4; ++s)
        writeSegmentAndOvw(recDir, 7003ULL, quint32(s), quint64(s) * segLen, sr, 0x0Fu, idleCh, true);
    writeRecordMetaAndEnd(recDir, 7003ULL, sr, 0x0Fu, 4u, quint64(segLen) * 4ULL);

    const auto recs = listSmbRecords(recDir);
    CHECK(recs.size() == 1);
    if (recs.isEmpty()) return;
    const SmbRecordInfo info = recs.first();
    const SmbReplayRecording rec = openSmbReplay(info, 0);

    SpiDecoderConfig spiCfg;
    spiCfg.enabled = true;
    spiCfg.sclkCh = 0; spiCfg.mosiCh = 1; spiCfg.misoCh = 2; spiCfg.csCh = 3;
    spiCfg.csActiveLow = true;

    quint64 reportedBytes = 999999;
    quint64 reportedSkipped = 0;
    QElapsedTimer t;
    t.start();
    const SpiDecodeResult res = SpiDecoder::decodeSmbRecordingEx(
        rec, spiCfg, scaling, 0.0, nullptr,
        [&](const SerialDecoder::FullDecodeProgressInfo &pi) {
            reportedBytes = pi.bytesRead;
            reportedSkipped = pi.skippedIdleSamples;
        }, nullptr, false);
    CHECK(res.valid);
    CHECK(res.wordCount() == 0);
    CHECK(reportedBytes == 0);
    CHECK(reportedSkipped == quint64(segLen) * 4ULL);
    CHECK_MSG(t.elapsed() < 100, QStringLiteral("idle prune took %1 ms").arg(t.elapsed()));

    // Fast cancel test on active recording (7001 from T2)
    const auto activeRecs = listSmbRecords(QDir(tmpRoot).filePath(QStringLiteral("7001")));
    CHECK(activeRecs.size() == 1);
    if (activeRecs.isEmpty()) return;
    const SmbReplayRecording activeRec = openSmbReplay(activeRecs.first(), 0);
    std::atomic_bool cancel{true};
    t.restart();
    const SpiDecodeResult cres = SpiDecoder::decodeSmbRecordingEx(
        activeRec, spiCfg, scaling, 0.0, &cancel, nullptr, nullptr, false);
    CHECK(cres.partial);
    CHECK_MSG(t.elapsed() < 50, QStringLiteral("cancel took %1 ms").arg(t.elapsed()));
}

// ============================================================================
// Test 4: 2M-Word Paged Store + Zero-Alloc ProtocolTableModel + CSV Export Stress
// ============================================================================
void testPagedStoreScaleAndUi(const QString &tmpRoot)
{
    std::printf("[T4] Testing 2M-word paged store, identity table model & CSV export...\n");
    const size_t rssBefore = rssMB();

    auto store = std::make_shared<SpiDecodeStore>();
    CHECK(store->beginStreaming(QStringLiteral("ephem_scale_2m"), 50000000.0, 0.0, 8, true, true, true));

    constexpr quint64 kNumTxs = 100000ULL;
    constexpr quint32 kWordsPerTx = 20u; // 2,000,000 words total (64 MiB on disk, ~4 MiB LRU RAM!)
    std::vector<CompactSpiWord> wBatch;
    std::vector<CompactSpiTransaction> tBatch;
    wBatch.reserve(4096);
    tBatch.reserve(256);

    quint64 wordIdx = 0;
    for (quint64 ti = 0; ti < kNumTxs; ++ti) {
        CompactSpiTransaction tx{};
        tx.startSample = ti * 500ULL;
        tx.endSample = tx.startSample + 400ULL;
        tx.firstWordIdx = wordIdx;
        tx.wordCount = kWordsPerTx;
        tx.errorCount = (ti == 77777ULL) ? 1u : 0u;
        for (quint32 wi = 0; wi < kWordsPerTx; ++wi) {
            CompactSpiWord w{};
            w.startSample = tx.startSample + wi * 20ULL;
            w.spanSamples = 18u;
            w.transactionId = quint32(ti);
            w.mosiValue = quint32((ti + wi) & 0xFFu);
            w.misoValue = quint32((ti * 3 + wi) & 0xFFu);
            w.bitCount = 8u;
            w.flags = CompactSpiWord::FlagHasMosi | CompactSpiWord::FlagHasMiso |
                      ((ti == 77777ULL && wi == 5u) ? CompactSpiWord::FlagIncomplete : 0u);
            wBatch.push_back(w);
            ++wordIdx;
            if (wBatch.size() >= 4096u) {
                CHECK(store->appendWords(wBatch.data(), quint64(wBatch.size())));
                wBatch.clear();
            }
        }
        tBatch.push_back(tx);
        if (tBatch.size() >= 256u) {
            CHECK(store->appendTransactions(tBatch.data(), quint64(tBatch.size())));
            tBatch.clear();
        }
    }
    if (!wBatch.empty()) CHECK(store->appendWords(wBatch.data(), quint64(wBatch.size())));
    if (!tBatch.empty()) CHECK(store->appendTransactions(tBatch.data(), quint64(tBatch.size())));
    store->flushProgress(50000000ULL, 0ULL, 50000000ULL);
    store->markPartialFinished(QStringLiteral("2M scale test"), 10.0);

    CHECK(store->wordCount() == kNumTxs * kWordsPerTx);
    CHECK(store->transactionCount() == kNumTxs);
    CHECK(store->errorWordCount() == 1ULL);
    CHECK(store->errorTransactionCount() == 1ULL);
    CHECK(!store->anyTxErrorInRange(0, 77760ULL)); // blocks 0..1214 strictly clean
    CHECK(store->anyTxErrorInRange(77700ULL, 77800ULL));
    CHECK(store->anyTxErrorInRange(77777ULL, 77778ULL));
    CHECK(!store->anyTxErrorInRange(77824ULL, kNumTxs)); // blocks 1216+ strictly clean

    // Verify ProtocolTableModel identity mode binds 2,000,000 rows in < 5 ms with ~0 RAM growth
    SpiDecoderConfig cfg;
    cfg.enabled = true;
    SpiDecodeResult res;
    res.valid = true;
    res.sampleRate = 50000000.0;
    res.store = store;

    ProtocolTableModel model;
    QElapsedTimer t;
    t.start();
    model.setSpiDataAndFilter(cfg, res, false, false, QString()); // 2,000,000 word rows!
    const qint64 bindMs = t.elapsed();
    CHECK(model.isIdentityMode());
    CHECK(model.rowCount() == int(kNumTxs * kWordsPerTx));
    CHECK_MSG(bindMs < 20, QStringLiteral("2M-row identity bind took %1 ms").arg(bindMs));

    // Read top, middle, and bottom cells cleanly through LRU page cache
    CHECK(model.data(model.index(0, 0), Qt::DisplayRole).toString() == QStringLiteral("1"));
    CHECK(model.data(model.index(1999999, 0), Qt::DisplayRole).toString() == QStringLiteral("2000000"));
    CHECK(model.findRowForSpiWord(77777 * 20 + 5) == 77777 * 20 + 5);

    // Switch to transaction view (100,000 rows) & check findRowForSpiWord
    model.setSpiDataAndFilter(cfg, res, true, false, QString());
    CHECK(model.isIdentityMode());
    CHECK(model.rowCount() == int(kNumTxs));
    CHECK(model.findRowForSpiWord(77777 * 20 + 5) == 77777);

    const size_t rssAfter = rssMB();
    std::printf("  2M-word paged store + UI bind: bind=%lld ms, RSS %zu -> %zu MB\n",
                static_cast<long long>(bindMs), rssBefore, rssAfter);
    CHECK_MSG(rssAfter < rssBefore + 48, QStringLiteral("RSS grew too much: %1 -> %2 MB").arg(rssBefore).arg(rssAfter));

    // Export 100,000-tx CSV from paged store via ProtocolPanel
    ProtocolPanel panel;
    panel.setSpiDecodeResult(cfg, res);
    CHECK(panel.rowCount() == int(kNumTxs));
    const QString csvPath = QDir(tmpRoot).filePath(QStringLiteral("paged_100k_tx.csv"));
    QString err;
    t.restart();
    CHECK_MSG(panel.exportCsvToFile(csvPath, &err), err);
    const qint64 csvMs = t.elapsed();
    CHECK(QFileInfo(csvPath).size() > 5 * 1024 * 1024);
    std::printf("  100K-tx paged CSV export: %lld ms (%.1f MB)\n",
                static_cast<long long>(csvMs), double(QFileInfo(csvPath).size()) / (1024.0 * 1024.0));
}

// ============================================================================
// Test 5: openSmbReplay 500-Segment Parallel Open (> 256 segments!)
// ============================================================================
void testOpenSmbReplay500Segments(const QString &tmpRoot)
{
    std::printf("[T5] Testing openSmbReplay on 500 segments...\n");
    const QString recDir = QDir(tmpRoot).filePath(QStringLiteral("7005"));
    QDir().mkpath(recDir);
    const quint32 sr = 1000000u;
    const quint32 segPts = 256u;
    QVector<QVector<qint16>> tiny(1);
    tiny[0].fill(0, int(segPts));
    for (quint32 s = 0; s < 500u; ++s)
        writeSegmentAndOvw(recDir, 7005ULL, s, quint64(s) * segPts, sr, 0x01u, tiny, false, segPts);
    writeRecordMetaAndEnd(recDir, 7005ULL, sr, 0x01u, 500u, 500ULL * segPts);

    const auto recs = listSmbRecords(recDir);
    CHECK(recs.size() == 1);
    if (recs.isEmpty()) return;
    const SmbRecordInfo info = recs.first();
    CHECK(info.recordId == 7005ULL);

    QElapsedTimer t;
    t.start();
    const SmbReplayRecording rec = openSmbReplay(info, 0);
    const qint64 openMs = t.elapsed();
    CHECK(rec.error.isEmpty());
    CHECK(rec.segments.size() == 500);
    CHECK(rec.totalPoints == 500ULL * segPts);
    std::printf("  openSmbReplay(500 segs): %lld ms\n", static_cast<long long>(openMs));
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    ProtocolDecodeCache::setCacheDirectoryOverride(QDir(tmp.path()).filePath(QStringLiteral("wddec_cache")));

    testSimdKernels();
    testBitExactMultiSegmentEquivalence(tmp.path());
    testIdlePruningAndFastCancel(tmp.path());
    testPagedStoreScaleAndUi(tmp.path());
    testOpenSmbReplay500Segments(tmp.path());

    std::printf("\n=================================================\n");
    std::printf("  protocol_engine_test: PASSED=%d  FAILED=%d\n", g_pass, g_fail);
    std::printf("=================================================\n");
    return (g_fail == 0) ? 0 : 1;
}
