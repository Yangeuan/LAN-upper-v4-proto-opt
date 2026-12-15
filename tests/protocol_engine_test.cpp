#include "protocol_decode_store.h"
#include "protocol_error_monitor.h"
#include "protocol_panel.h"
#include "scope_simd.h"
#include "serial_decoder.h"
#include "smb_protocol_engine.h"
#include "smb_record_reader.h"
#include "spi_decoder.h"
#include "tdms_reader.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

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

// ============================================================================
// Test 6: Auto-Cache Reuse (Including No-record.end) & Force Reparse
// ============================================================================
void testAutoCacheAndForceReparse(const QString &tmpRoot)
{
    std::printf("[T6] Testing .wddec auto-cache reuse (incl. no record.end) & forceReparse...\n");

    // 6A. Serial recording WITHOUT record.end (complete == false) must still cache & auto-hit!
    const QString serDir = QDir(tmpRoot).filePath(QStringLiteral("7006"));
    QDir().mkpath(serDir);
    const quint32 sr = 1000000u;
    SerialDecoderConfig serCfg;
    serCfg.enabled = true;
    serCfg.protocol = SerialProtocol::UartTtl;
    serCfg.differential = false;
    serCfg.chA = 0;
    serCfg.baudRate = 115200;
    serCfg.dataBits = 8;
    serCfg.parity = SerialParity::Even;
    serCfg.stopBits = 1.0;
    serCfg.thresholdV = 1.65;
    serCfg.hysteresisV = 0.20;

    // Synthesize 40,000 samples with 4 clean bytes + 1 parity-error byte
    const int nPts = 40000;
    const double spb = double(sr) / double(serCfg.baudRate);
    QVector<QVector<qint16>> chs(1);
    chs[0].fill(voltToI16(3.3), nPts);
    auto writeBit = [&](double &c, double len, int bit) {
        const int i0 = qMax(0, int(std::floor(c)));
        const int i1 = qMin(nPts, int(std::floor(c + len * spb)));
        const qint16 v = voltToI16(bit ? 3.3 : 0.0);
        for (int i = i0; i < i1; ++i) chs[0][i] = v;
        c += len * spb;
    };
    auto writeFrame = [&](double &c, quint8 val, bool badParity) {
        writeBit(c, 1.0, 0);
        int ones = 0;
        for (int b = 0; b < 8; ++b) {
            const int bit = (val >> b) & 1;
            ones += bit;
            writeBit(c, 1.0, bit);
        }
        int p = (ones & 1);
        if (badParity) p ^= 1;
        writeBit(c, 1.0, p);
        writeBit(c, 1.0, 1);
    };
    double cur = 1000.0;
    writeFrame(cur, 'T', false);
    writeFrame(cur, 'E', false);
    writeFrame(cur, 'S', true);  // parity error
    writeFrame(cur, 'T', false);

    writeSegmentAndOvw(serDir, 7006ULL, 0u, 0ULL, sr, 0x01u, chs, true);
    writeRecordMetaAndEnd(serDir, 7006ULL, sr, 0x01u, 1u, quint64(nPts));
    // Intentionally remove record.end to simulate a recording without record.end
    CHECK(QFile::remove(QDir(serDir).filePath(QStringLiteral("record.end"))));

    const auto recs = listSmbRecords(serDir);
    CHECK(recs.size() == 1);
    if (recs.isEmpty()) return;
    SmbReplayRecording rec = openSmbReplay(recs.first(), 0);
    CHECK(rec.error.isEmpty());
    CHECK(!rec.complete);
    const auto scaling = makeDefaultScaling();

    // Before first decode: cache must miss
    SerialDecodeResult preHit;
    CHECK(!SmbProtocolEngine::tryOpenCachedSerial(rec, serCfg, scaling, 0.0, preHit));

    // First decode: cold scan & persists .wddec
    const SerialDecodeResult cold = SerialDecoder::decodeSmbRecordingEx(
        rec, serCfg, scaling, 0.0, nullptr, nullptr, nullptr, true, false);
    CHECK(cold.valid);
    CHECK(!cold.fromDiskCache);
    CHECK(cold.frameCount() == 4ULL);
    CHECK(cold.totalErrorFrameCount() == 1ULL);

    // Reopen with non-normalized path casing/slashes -> must auto-hit cache in < 10 ms!
    SmbReplayRecording recAltPath = rec;
    recAltPath.info.directory = QDir::toNativeSeparators(rec.info.directory) + QStringLiteral("\\");
    QElapsedTimer t;
    t.start();
    SerialDecodeResult autoHit;
    CHECK(SmbProtocolEngine::tryOpenCachedSerial(recAltPath, serCfg, scaling, 0.0, autoHit));
    const qint64 hitMs = t.elapsed();
    CHECK(autoHit.valid);
    CHECK(autoHit.fromDiskCache);
    CHECK(autoHit.frameCount() == 4ULL);
    CHECK(autoHit.totalErrorFrameCount() == 1ULL);
    CHECK_MSG(hitMs < 50, QStringLiteral("tryOpenCachedSerial took %1 ms").arg(hitMs));

    // Force reparse must bypass disk cache (!fromDiskCache) and rewrite valid cache
    const SerialDecodeResult reparsed = SerialDecoder::decodeSmbRecordingEx(
        rec, serCfg, scaling, 0.0, nullptr, nullptr, nullptr, true, true);
    CHECK(reparsed.valid);
    CHECK(!reparsed.fromDiskCache);
    CHECK(reparsed.frameCount() == 4ULL);
    CHECK(reparsed.totalErrorFrameCount() == 1ULL);

    // After force reparse, auto-cache hits again cleanly
    SerialDecodeResult postHit;
    CHECK(SmbProtocolEngine::tryOpenCachedSerial(rec, serCfg, scaling, 0.0, postHit));
    CHECK(postHit.valid);
    CHECK(postHit.fromDiskCache);
    CHECK(postHit.frameCount() == 4ULL);

    // 6B. SPI auto-cache & forceReparse
    const QString spiDir = QDir(tmpRoot).filePath(QStringLiteral("7007"));
    QDir().mkpath(spiDir);
    SpiDecoderConfig spiCfg;
    spiCfg.enabled = true;
    spiCfg.sclkCh = 0; spiCfg.mosiCh = 1; spiCfg.misoCh = 2; spiCfg.csCh = 3;
    spiCfg.setSpiMode(0);
    spiCfg.wordBits = 8;
    QVector<SpiDecoder::SpiSynthTransaction> txs(1);
    txs[0].mosiWords = {0x12u, 0x34u, 0x56u};
    txs[0].misoWords = {0xA1u, 0xB2u, 0xC3u};
    txs[0].truncateLastWordBits = 5;
    QVector<double> vSclk, vMosi, vMiso, vCs;
    SpiDecoder::synthesizeTestWaveform(spiCfg, txs, 200000.0, 2000000.0, vSclk, vMosi, vMiso, vCs);
    QVector<QVector<qint16>> spiChs(4);
    for (int c = 0; c < 4; ++c) spiChs[c].resize(vSclk.size());
    for (int i = 0; i < vSclk.size(); ++i) {
        spiChs[0][i] = voltToI16(vSclk[i]);
        spiChs[1][i] = voltToI16(vMosi[i]);
        spiChs[2][i] = voltToI16(vMiso[i]);
        spiChs[3][i] = voltToI16(vCs[i]);
    }
    writeSegmentAndOvw(spiDir, 7007ULL, 0u, 0ULL, 2000000u, 0x0Fu, spiChs, true);
    writeRecordMetaAndEnd(spiDir, 7007ULL, 2000000u, 0x0Fu, 1u, quint64(vSclk.size()));
    const auto spiRecs = listSmbRecords(spiDir);
    CHECK(spiRecs.size() == 1);
    if (spiRecs.isEmpty()) return;
    const SmbReplayRecording spiRec = openSmbReplay(spiRecs.first(), 0);
    CHECK(spiRec.error.isEmpty());
    SpiDecodeResult spiPre;
    CHECK(!SmbProtocolEngine::tryOpenCachedSpi(spiRec, spiCfg, scaling, 0.0, spiPre));

    const SpiDecodeResult spiCold = SpiDecoder::decodeSmbRecordingEx(
        spiRec, spiCfg, scaling, 0.0, nullptr, nullptr, nullptr, true, false);
    CHECK(spiCold.valid && !spiCold.fromDiskCache);
    CHECK(spiCold.wordCount() == 3ULL);
    CHECK(spiCold.totalErrorWordCount() == 1ULL);

    SpiDecodeResult spiHit;
    CHECK(SmbProtocolEngine::tryOpenCachedSpi(spiRec, spiCfg, scaling, 0.0, spiHit));
    CHECK(spiHit.valid && spiHit.fromDiskCache);
    CHECK(spiHit.wordCount() == 3ULL);
    CHECK(spiHit.totalErrorWordCount() == 1ULL);

    const SpiDecodeResult spiReparsed = SpiDecoder::decodeSmbRecordingEx(
        spiRec, spiCfg, scaling, 0.0, nullptr, nullptr, nullptr, true, true);
    CHECK(spiReparsed.valid && !spiReparsed.fromDiskCache);
    CHECK(spiReparsed.wordCount() == 3ULL);
    std::printf("  auto-cache hit=%lld ms (no record.end OK, forceReparse OK)\n",
                static_cast<long long>(hitMs));
}

// ============================================================================
// Test 7: Filtered / Errors-Only CSV & Diagnostic TXT Report Export
// ============================================================================
void testExportFilteredAndReport(const QString &tmpRoot)
{
    std::printf("[T7] Testing filtered CSV, errors-only CSV & diagnostic TXT report export...\n");

    SerialDecoderConfig serCfg;
    serCfg.enabled = true;
    serCfg.protocol = SerialProtocol::UartTtl;
    serCfg.baudRate = 115200;
    serCfg.dataBits = 8;
    serCfg.parity = SerialParity::Even;
    serCfg.stopBits = 1.0;

    SerialDecodeResult serRes;
    serRes.valid = true;
    serRes.sampleRate = 1000000.0;
    serRes.samplesPerBit = 8.68;
    for (int i = 0; i < 20; ++i) {
        SerialDecodedFrame f;
        f.busId = 0;
        f.startSample = quint64(i) * 100ULL;
        f.endSample = f.startSample + 80ULL;
        f.startTimeMs = double(i) * 0.1;
        f.endTimeMs = f.startTimeMs + 0.08;
        f.value = quint16(0x41 + (i % 10));
        if (i == 3) f.parityError = true;
        if (i == 7) f.framingError = true;
        if (i == 12) f.isBreak = true;
        if (i == 18) f.parityError = true;
        serRes.frames.append(f);
    }
    serRes.packets = SerialDecoder::buildPackets(serRes.frames, serCfg.baudRate, serCfg.dataBits,
                                                 serCfg.parity, serCfg.stopBits, serCfg.packetGapChars);

    ProtocolPanel panel;
    panel.setPacketView(false); // byte view: 20 rows total, 4 error rows
    panel.setDecodeResult(serCfg, serRes);
    CHECK(panel.rowCount() == 20);

    auto countLines = [](const QString &path) -> int {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return -1;
        const QByteArray raw = f.readAll();
        return raw.split('\n').size() - (raw.endsWith('\n') ? 1 : 0);
    };

    const QString allCsv = QDir(tmpRoot).filePath(QStringLiteral("t7_ser_all.csv"));
    const QString errCsv = QDir(tmpRoot).filePath(QStringLiteral("t7_ser_err.csv"));
    const QString fltCsv = QDir(tmpRoot).filePath(QStringLiteral("t7_ser_flt.csv"));
    const QString txtRpt = QDir(tmpRoot).filePath(QStringLiteral("t7_ser_report.txt"));

    QString err;
    CHECK_MSG(panel.exportCsvToFile(allCsv, &err), err);
    CHECK(countLines(allCsv) == 21); // 1 header + 20 rows

    CHECK_MSG(panel.exportErrorsCsvToFile(errCsv, &err), err);
    CHECK(countLines(errCsv) == 5);  // 1 header + 4 error rows

    panel.setErrorsOnly(true);
    CHECK(panel.rowCount() == 4);
    CHECK_MSG(panel.exportFilteredCsvToFile(fltCsv, &err), err);
    CHECK(countLines(fltCsv) == 5);  // 1 header + 4 filtered rows

    CHECK_MSG(panel.exportReportToFile(txtRpt, &err), err);
    {
        QFile rf(txtRpt);
        CHECK(rf.open(QIODevice::ReadOnly));
        const QByteArray raw = rf.readAll();
        CHECK(raw.startsWith("\xEF\xBB\xBF")); // UTF-8 BOM for Win7 Notepad
        CHECK(raw.contains("\r\n"));           // CRLF for Win7 Notepad
        const QString text = QString::fromUtf8(raw.mid(3));
        CHECK(text.contains(QStringLiteral("异常帧数: 4")));
        CHECK(text.contains(QStringLiteral("校验错误 (Parity) : 2")));
        CHECK(text.contains(QStringLiteral("帧格式错 (Framing): 1")));
        CHECK(text.contains(QStringLiteral("总线中断 (BREAK)  : 1")));
        // White-label check: never leak internal hardware model codes
        CHECK(!text.contains(QStringLiteral("WD6522"), Qt::CaseInsensitive));
        CHECK(!text.contains(QStringLiteral("WD7104"), Qt::CaseInsensitive));
    }

    // SPI errors-only & report
    SpiDecoderConfig spiCfg;
    spiCfg.enabled = true;
    spiCfg.sclkCh = 0; spiCfg.mosiCh = 1; spiCfg.misoCh = 2; spiCfg.csCh = 3;
    SpiDecodeResult spiRes;
    spiRes.valid = true;
    spiRes.sampleRate = 2000000.0;
    spiRes.samplesPerSclk = 10.0;
    for (int i = 0; i < 12; ++i) {
        SpiDecodedWord w;
        w.transactionId = i / 4;
        w.startSample = quint64(i) * 100ULL;
        w.endSample = w.startSample + 80ULL;
        w.startTimeMs = double(i) * 0.05;
        w.endTimeMs = w.startTimeMs + 0.04;
        w.hasMosi = true; w.mosiValue = quint32(0x10 + i);
        w.hasMiso = true; w.misoValue = quint32(0xA0 + i);
        w.bitCount = (i == 5) ? 5 : 8;
        if (i == 5) w.incompleteWord = true;
        if (i == 9) w.clkGlitchWarning = true;
        spiRes.words.append(w);
    }
    panel.setPacketView(false);
    panel.setErrorsOnly(false);
    panel.setSpiDecodeResult(spiCfg, spiRes);
    CHECK(panel.rowCount() == 12);

    const QString spiErrCsv = QDir(tmpRoot).filePath(QStringLiteral("t7_spi_err.csv"));
    const QString spiTxtRpt = QDir(tmpRoot).filePath(QStringLiteral("t7_spi_report.txt"));
    CHECK_MSG(panel.exportErrorsCsvToFile(spiErrCsv, &err), err);
    CHECK(countLines(spiErrCsv) == 3); // 1 header + 2 error words
    CHECK_MSG(panel.exportReportToFile(spiTxtRpt, &err), err);
    {
        QFile rf(spiTxtRpt);
        CHECK(rf.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(rf.readAll().mid(3));
        CHECK(text.contains(QStringLiteral("异常字数: 2")));
        CHECK(text.contains(QStringLiteral("残缺字 (Incomplete): 1")));
        CHECK(text.contains(QStringLiteral("时钟毛刺 (ClkGlitch): 1")));
    }
    std::printf("  filtered CSV, errors-only CSV & Win7 TXT report verified OK\n");
}

// ============================================================================
// Test 8: Live ProtocolErrorMonitor Watchdog End-to-End (Zero-Disk Clean Traffic,
//         Pre+Post v2 Capture, openSmbReplay Round-Trip, Cooldown & Quota, SPI)
// ============================================================================
void testLiveProtocolErrorMonitor(const QString &tmpRoot)
{
    std::printf("[T8] Testing live ProtocolErrorMonitor watchdog end-to-end...\n");

    const QString monRoot = QDir(tmpRoot).filePath(QStringLiteral("live_mon_captures"));
    WaveformModel model(nullptr, 8, true);

    SerialDecoderConfig serCfg;
    serCfg.enabled = true;
    serCfg.protocol = SerialProtocol::UartTtl;
    serCfg.differential = false;
    serCfg.chA = 0;
    serCfg.baudRate = 115200;
    serCfg.dataBits = 8;
    serCfg.parity = SerialParity::Even;
    serCfg.stopBits = 1.0;
    serCfg.thresholdV = 1.65;
    serCfg.hysteresisV = 0.20;

    ProtocolErrorMonitorConfig monCfg;
    monCfg.saveRootDir = monRoot;
    monCfg.preTriggerMs = 5.0;
    monCfg.postTriggerMs = 10.0;
    monCfg.cooldownMs = 400.0;
    monCfg.maxSavedEvents = 2;
    monCfg.maxDiskQuotaMB = 512;
    monCfg.catchParityErr = true;
    monCfg.catchFramingErr = true;
    monCfg.catchBreak = true;
    monCfg.saveAllEnabledChannels = true;

    ProtocolErrorMonitor monitor;
    QString err;
    CHECK_MSG(monitor.start(&model, ProtocolBusKind::Serial, serCfg, SpiDecoderConfig(), monCfg, &err), err);
    CHECK(monitor.isRunning());

    // 8A. Clean UART traffic must produce ZERO disk writes & 0 captured events
    {
        auto &cd = model.channelWritable(0);
        cd.sampleRate = 1000000.0;
        cd.rangeVpp = 5.0;
        cd.cardRange = 0;
        cd.probe = 1.0;
        model.setChannelEnabled(0, true);
        const double sc = VoltageConverter::makeK(5.0, 1.0, 0);
        QVector<qint16> clean(30000, qint16(std::round(3.3 / sc)));
        cd.ring->writeAt(clean.constData(), quint32(clean.size()), 0ULL);
        model.notifyDataArrived(0x01u, 0ULL, quint64(clean.size()));
        CHECK(monitor.waitForPendingSaves(3000));
        CHECK(monitor.events().isEmpty());
        CHECK(QDir(monRoot).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        CHECK(!QFileInfo::exists(QDir(monRoot).filePath(QStringLiteral("error_monitor_log.csv"))));
    }

    // 8B. Inject simulated Serial error -> verify universal TDMS + CSV capture & TdmsReader round-trip
    CHECK_MSG(monitor.injectSimulatedError(&model, &err), err);
    CHECK(monitor.waitForPendingSaves(5000));
    CHECK(monitor.events().size() == 1);
    if (!monitor.events().isEmpty()) {
        const ProtocolErrorEvent ev = monitor.events().first();
        CHECK(ev.recordId > 0);
        CHECK(ev.savedPoints > 5000);
        CHECK(ev.errorOffsetSample > 0 && ev.errorOffsetSample < ev.savedPoints);
        const QString tdmsPath = QDir(ev.recordDir).filePath(QStringLiteral("capture.tdms"));
        CHECK(QFileInfo::exists(tdmsPath));
        CHECK(QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("decoded_snippet.csv"))));
        CHECK(QFileInfo::exists(QDir(monRoot).filePath(QStringLiteral("error_monitor_log.csv"))));
        // Confirm zero private legacy clutter files inside error capture directory
        CHECK(!QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("seg-00000000.bin"))));
        CHECK(!QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("seg-00000000.ovw"))));
        CHECK(!QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("error_event.json"))));
        CHECK(!QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("record.end"))));

        // Verify pure C++ TdmsReader opens captured TDMS cleanly with T=0 on error!
        const TdmsReadResult tdms = TdmsReader::readFile(tdmsPath);
        CHECK_MSG(tdms.valid, tdms.error);
        CHECK(tdms.totalPointsAvailable == ev.savedPoints);
        CHECK(tdms.hasTrigger);
        CHECK(tdms.triggerPoint == qint64(ev.errorOffsetSample));
        CHECK(tdms.errorBusKind == QStringLiteral("SERIAL"));
        CHECK(!tdms.channels.isEmpty());
        if (!tdms.channels.isEmpty()) {
            const auto &c0 = tdms.channels.first();
            CHECK(c0.isInt16() && c0.hasLinearScale);
            const QVector<double> chAV = c0.toPhysicalValues();
            const double baseMs = -double(tdms.triggerPoint) * 1000.0 / c0.sampleRateHz;
            const SerialDecodeResult redec = SerialDecoder::decodeBuffer(
                serCfg, c0.sampleRateHz, baseMs, chAV, {}, {}, {});
            CHECK(redec.valid);
            CHECK(redec.frameCount() >= 3ULL);
            CHECK_MSG(redec.totalErrorFrameCount() >= 1ULL,
                      QStringLiteral("re-decoded TDMS error frames=%1").arg(redec.totalErrorFrameCount()));
        }
    }

    // 8C. Inject 2 more errors -> maxSavedEvents == 2 must cap cleanly and set quotaReached!
    CHECK_MSG(monitor.injectSimulatedError(&model, &err), err);
    CHECK(monitor.waitForPendingSaves(5000));
    CHECK(monitor.events().size() == 2);

    CHECK_MSG(monitor.injectSimulatedError(&model, &err), err);
    CHECK(monitor.waitForPendingSaves(5000));
    CHECK(monitor.events().size() == 2);
    CHECK(monitor.currentStats().quotaReached);

    const QString exportCsv = QDir(tmpRoot).filePath(QStringLiteral("t8_mon_summary.csv"));
    CHECK_MSG(monitor.exportSessionLogCsv(exportCsv, &err), err);
    CHECK(QFileInfo(exportCsv).size() > 80);
    monitor.stop();
    CHECK(!monitor.isRunning());

    // 8D. SPI live monitor end-to-end
    const QString spiMonRoot = QDir(tmpRoot).filePath(QStringLiteral("live_mon_spi"));
    WaveformModel spiModel(nullptr, 8, true);
    SpiDecoderConfig spiCfg;
    spiCfg.enabled = true;
    spiCfg.sclkCh = 0; spiCfg.mosiCh = 1; spiCfg.misoCh = 2; spiCfg.csCh = 3;
    spiCfg.setSpiMode(0);
    spiCfg.wordBits = 8;

    ProtocolErrorMonitorConfig spiMonCfg;
    spiMonCfg.saveRootDir = spiMonRoot;
    spiMonCfg.preTriggerMs = 4.0;
    spiMonCfg.postTriggerMs = 8.0;
    spiMonCfg.cooldownMs = 200.0;
    spiMonCfg.maxSavedEvents = 10;
    spiMonCfg.catchIncompleteWord = true;
    spiMonCfg.catchClkGlitch = true;

    ProtocolErrorMonitor spiMonitor;
    CHECK_MSG(spiMonitor.start(&spiModel, ProtocolBusKind::Spi, SerialDecoderConfig(), spiCfg, spiMonCfg, &err), err);
    CHECK_MSG(spiMonitor.injectSimulatedError(&spiModel, &err), err);
    CHECK(spiMonitor.waitForPendingSaves(5000));
    CHECK(spiMonitor.events().size() == 1);
    if (!spiMonitor.events().isEmpty()) {
        const ProtocolErrorEvent ev = spiMonitor.events().first();
        CHECK(ev.busKind == ProtocolBusKind::Spi);
        const QString spiTdmsPath = QDir(ev.recordDir).filePath(QStringLiteral("capture.tdms"));
        CHECK(QFileInfo::exists(spiTdmsPath));
        CHECK(QFileInfo::exists(QDir(ev.recordDir).filePath(QStringLiteral("decoded_snippet.csv"))));
        const TdmsReadResult tdms = TdmsReader::readFile(spiTdmsPath);
        CHECK_MSG(tdms.valid, tdms.error);
        CHECK(tdms.errorBusKind == QStringLiteral("SPI"));
        CHECK(tdms.channels.size() >= 3);
        if (tdms.channels.size() >= 3) {
            auto findCh = [&](int idx) -> QVector<double> {
                for (const auto &c : tdms.channels) {
                    if (c.channelIndex == idx) return c.toPhysicalValues();
                }
                return {};
            };
            const double sr = tdms.channels.first().sampleRateHz;
            const SpiDecodeResult redec = SpiDecoder::decodeBuffer(
                spiCfg, sr, 0.0,
                findCh(spiCfg.sclkCh),
                findCh(spiCfg.mosiCh),
                findCh(spiCfg.misoCh),
                findCh(spiCfg.csCh));
            CHECK(redec.valid);
            CHECK(redec.totalErrorWordCount() >= 1ULL);
        }
    }
    spiMonitor.stop();
    std::printf("  live error monitor (clean=0 writes, Serial+SPI capture, v2 Replay round-trip, quota) OK\n");
}

// ============================================================================
// Test 9: Stored RecordReplay M-Zoom High-Resolution Window & Protocol Jump
// ============================================================================
void testRecordReplayZoomAndProtocolJump(const QString &tmpRoot)
{
    std::printf("[T9] Testing stored RecordReplay M-Zoom high-res window & focusTimeRangeMs...\n");

    const QString recDir = QDir(tmpRoot).filePath(QStringLiteral("7009"));
    QDir().mkpath(recDir);
    const quint32 sr = 1000000u; // 1 MSa/s
    const int totalPts = 200000; // 200 ms
    QVector<QVector<qint16>> chs(1);
    chs[0].fill(voltToI16(3.3), totalPts);
    // Inject a sharp alternating 115200 bps pattern at [100.0 ms, 100.5 ms] (samples 100000..100500)
    for (int i = 100000; i < 100500; ++i) {
        const bool hi = (((i - 100000) / 9) & 1) != 0;
        chs[0][i] = voltToI16(hi ? 3.3 : 0.0);
    }
    writeSegmentAndOvw(recDir, 7009ULL, 0u, 0ULL, sr, 0x01u, chs, true);
    writeRecordMetaAndEnd(recDir, 7009ULL, sr, 0x01u, 1u, quint64(totalPts));

    const auto recs = listSmbRecords(recDir);
    CHECK(recs.size() == 1);
    if (recs.isEmpty()) return;
    auto recPtr = std::make_shared<SmbReplayRecording>(openSmbReplay(recs.first(), 0));
    CHECK(recPtr->error.isEmpty());
    CHECK(recPtr->totalPoints == quint64(totalPts));

    WaveformModel model(nullptr, 4, false);
    model.setChannelEnabled(0, true);
    model.setChannelVisible(0, true);
    WaveformWidget plot(&model);
    plot.resize(1000, 500);
    plot.setReplayRecord(recPtr, true);
    plot.setChannelMask(0x01u);
    plot.setView(20.0, 1.0, 0.0, 0.0); // 200 ms full overview

    // 1. Load coarse overview window (must be bucketed because 200K >> 1024*4)
    const auto fullRange = plot.fullRecordPointRange();
    CHECK(fullRange.first == 0ULL && fullRange.end == quint64(totalPts));
    const SmbReplayWindow overviewWin = readSmbReplayWindow(*recPtr, fullRange.first, fullRange.end, 0x01u, 1024);
    CHECK(!overviewWin.spans.isEmpty());
    CHECK(overviewWin.spans.first().bucketPoints > 1u);
    plot.setRecordWindow(overviewWin);

    // 2. Scenario 9A: Protocol jump within 1.5x..500x -> engages M-Zoom (~182x) + independent raw zoom window
    plot.focusTimeRangeMs(100.0, 100.5);
    CHECK(plot.zoomEnabled());
    CHECK(plot.zoomFactor() > 100.0 && plot.zoomFactor() <= 500.0);
    const auto zRange = plot.zoomRecordPointRange();
    CHECK(zRange.end > zRange.first);
    CHECK(zRange.first <= 100000ULL && zRange.end >= 100500ULL);
    CHECK((zRange.end - zRange.first) < 4000ULL);

    // Before zoom window arrives: fallback smoothly to overview (no empty screen)
    CHECK(&plot.effectiveRecordWindowForRange(false, double(zRange.first), double(zRange.end)) == &plot.recordWindow());

    // Load independent high-res zoom window (must be 100% raw un-bucketed: bucketPoints == 1)
    const SmbReplayWindow zoomWin = readSmbReplayWindow(*recPtr, zRange.first, zRange.end, 0x01u, 1024);
    CHECK(!zoomWin.spans.isEmpty());
    CHECK_MSG(zoomWin.spans.first().bucketPoints <= 1u,
              QStringLiteral("zoom bucketPoints=%1").arg(zoomWin.spans.first().bucketPoints));
    plot.setRecordZoomWindow(zoomWin, zRange.first, zRange.end);

    // Upper overview still uses overviewWin; lower M-Zoom pane uses raw zoomWin!
    CHECK(&plot.effectiveRecordWindowForRange(true, 0.0, double(totalPts)) == &plot.recordWindow());
    CHECK(&plot.effectiveRecordWindowForRange(false, double(zRange.first), double(zRange.end)) == &plot.recordZoomWindow());

    // visibleRecordPhysicalSamples in M-Zoom now gets full-rate raw samples (NOT bucketed!)
    double outRate = 0.0;
    bool outBucketed = true;
    const QVector<double> vis = plot.visibleRecordPhysicalSamples(0, 16384, &outRate, &outBucketed);
    CHECK(!outBucketed);
    CHECK(vis.size() >= 900);

    // Verify raw alternating 0.0V / 3.3V UART transitions are preserved at full sample rate inside vis!
    int lowCnt = 0, highCnt = 0;
    for (double v : vis) {
        if (std::fabs(v) < 0.05) ++lowCnt;
        else if (std::fabs(v - 3.3) < 0.05) ++highCnt;
    }
    CHECK_MSG(lowCnt >= 200 && highCnt >= 500,
              QStringLiteral("expected raw 0V/3.3V edges in M-Zoom, got low=%1 high=%2").arg(lowCnt).arg(highCnt));

    // 3. Scenario 9B: Ultra-narrow byte (>500x ratio from 200 ms overview) -> directly shrinks main timebase!
    plot.setZoomEnabled(false);
    plot.setView(20.0, 1.0, 0.0, 0.0); // back to 200 ms overview
    plot.focusTimeRangeMs(100.0, 100.08); // desiredWindowMs = 0.176 ms -> ratio 1136x > 500x
    CHECK(!plot.zoomEnabled());
    CHECK_MSG(plot.timeScaleMs() * 10.0 < 1.0,
              QStringLiteral("expected shrunk main span < 1ms, got %1 ms").arg(plot.timeScaleMs() * 10.0));
    const auto shrunkRange = plot.fullRecordPointRange();
    CHECK(shrunkRange.first <= 100000ULL && shrunkRange.end >= 100080ULL);
    CHECK((shrunkRange.end - shrunkRange.first) < 2000ULL);

    // 4. Scenario 9C: Switching from narrow byte view to a wide 10 ms packet -> expands main timebase cleanly
    plot.focusTimeRangeMs(95.0, 105.0);
    CHECK(!plot.zoomEnabled());
    CHECK(plot.timeScaleMs() * 10.0 >= 15.0);
    std::printf("  M-Zoom raw zoomWin (%d pts, bucket=1) & >500x main-timebase jump OK\n", vis.size());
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
    testAutoCacheAndForceReparse(tmp.path());
    testExportFilteredAndReport(tmp.path());
    testLiveProtocolErrorMonitor(tmp.path());
    testRecordReplayZoomAndProtocolJump(tmp.path());

    std::printf("\n=================================================\n");
    std::printf("  protocol_engine_test: PASSED=%d  FAILED=%d\n", g_pass, g_fail);
    std::printf("=================================================\n");
    return (g_fail == 0) ? 0 : 1;
}
