#include "serial_decoder.h"
#include "smb_record_reader.h"
#include "spi_decoder.h"
#include "voltageconverter.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#endif

namespace {

double currentRssMb()
{
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return double(pmc.WorkingSetSize) / (1024.0 * 1024.0);
#endif
    return 0.0;
}

double peakRssMb()
{
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return double(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
#endif
    return 0.0;
}

// Writes a valid WD22 v2 recording (record.json, record.end, seg-*.bin, optional seg-*.ovw)
struct BenchRecordSpec {
    QString dirPath;
    quint64 recordId = 90001;
    quint32 sampleRate = 50000000u; // 50 MS/s (WD7104)
    quint32 channelMask = 0x0Fu;    // 4 channels
    quint32 segCount = 8;
    quint32 pointsPerSeg = 16u * 1024u * 1024u; // 16M pts/ch/seg * 4ch * 2B = 128 MiB/seg -> 8 segs = 1 GiB
    quint32 blockPoints = 1024u * 1024u;        // 1M pts/block
    bool writeOvw = true;
};

void writeSegmentAndOvw(const BenchRecordSpec &spec, quint32 segIdx, quint64 firstPoint,
                        const std::function<void(quint32 blkLocalStart, quint32 blkPts,
                                                 std::vector<qint16> *chBufs)> &fillBlock)
{
    const quint32 nCh = qPopulationCount(spec.channelMask);
    const QString binPath = QDir(spec.dirPath).filePath(
        QStringLiteral("seg-%1.bin").arg(segIdx, 8, 10, QLatin1Char('0')));
    QFile bin(binPath);
    if (!bin.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        std::fprintf(stderr, "Failed to create %s\n", qPrintable(binPath));
        std::exit(2);
    }

    uchar hdr[64]{};
    std::memcpy(hdr, "WD22", 4);
    qToLittleEndian<quint16>(2, hdr + 4);
    qToLittleEndian<quint16>(64, hdr + 6);
    qToLittleEndian<quint32>(0x10u, hdr + 8);
    qToLittleEndian<quint32>(segIdx, hdr + 12);
    qToLittleEndian<quint64>(spec.recordId, hdr + 16);
    qToLittleEndian<quint32>(spec.channelMask, hdr + 24);
    qToLittleEndian<quint32>(spec.sampleRate, hdr + 28);
    qToLittleEndian<quint64>(firstPoint, hdr + 32);
    qToLittleEndian<quint32>(spec.pointsPerSeg, hdr + 40);
    bin.write(reinterpret_cast<const char *>(hdr), 64);

    const quint32 bucketPts = SmbOverviewBucketPoints; // 256
    const quint32 bucketCnt = (spec.pointsPerSeg + bucketPts - 1u) / bucketPts;
    std::vector<std::vector<qint16>> ovwRows;
    if (spec.writeOvw) {
        ovwRows.resize(nCh);
        for (quint32 s = 0; s < nCh; ++s) {
            ovwRows[s].resize(size_t(bucketCnt) * 2u);
            for (quint32 b = 0; b < bucketCnt; ++b) {
                ovwRows[s][b * 2u] = 32767;
                ovwRows[s][b * 2u + 1u] = -32768;
            }
        }
    }

    std::vector<std::vector<qint16>> chBufs(nCh);
    for (quint32 s = 0; s < nCh; ++s) chBufs[s].resize(spec.blockPoints);

    quint32 pos = 0;
    while (pos < spec.pointsPerSeg) {
        const quint32 cnt = qMin(spec.blockPoints, spec.pointsPerSeg - pos);
        fillBlock(pos, cnt, chBufs.data());

        uchar cntLe[4];
        qToLittleEndian<quint32>(cnt, cntLe);
        bin.write(reinterpret_cast<const char *>(cntLe), 4);
        for (quint32 s = 0; s < nCh; ++s) {
            bin.write(reinterpret_cast<const char *>(chBufs[s].data()), qint64(cnt) * 2);
            if (spec.writeOvw) {
                const qint16 *p = chBufs[s].data();
                qint16 *dst = ovwRows[s].data();
                for (quint32 i = 0; i < cnt; ) {
                    const quint32 g = pos + i;
                    const quint32 b = g / bucketPts;
                    const quint32 inB = g % bucketPts;
                    const quint32 chunk = qMin(cnt - i, bucketPts - inB);
                    qint16 mn = p[i], mx = p[i];
                    for (quint32 k = 1; k < chunk; ++k) {
                        if (p[i + k] < mn) mn = p[i + k];
                        if (p[i + k] > mx) mx = p[i + k];
                    }
                    if (mn < dst[b * 2u]) dst[b * 2u] = mn;
                    if (mx > dst[b * 2u + 1u]) dst[b * 2u + 1u] = mx;
                    i += chunk;
                }
            }
        }
        pos += cnt;
    }
    bin.close();

    if (spec.writeOvw) {
        const QString ovwPath = QDir(spec.dirPath).filePath(
            QStringLiteral("seg-%1.ovw").arg(segIdx, 8, 10, QLatin1Char('0')));
        QFile ovw(ovwPath);
        if (ovw.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            uchar oh[44]{};
            std::memcpy(oh, "WDOV", 4);
            qToLittleEndian<quint16>(1, oh + 4);
            qToLittleEndian<quint16>(44, oh + 6);
            qToLittleEndian<quint64>(spec.recordId, oh + 8);
            qToLittleEndian<quint32>(segIdx, oh + 16);
            qToLittleEndian<quint32>(spec.channelMask, oh + 20);
            qToLittleEndian<quint64>(firstPoint, oh + 24);
            qToLittleEndian<quint32>(spec.pointsPerSeg, oh + 32);
            qToLittleEndian<quint32>(bucketPts, oh + 36);
            qToLittleEndian<quint32>(bucketCnt, oh + 40);
            ovw.write(reinterpret_cast<const char *>(oh), 44);
            for (quint32 s = 0; s < nCh; ++s)
                ovw.write(reinterpret_cast<const char *>(ovwRows[s].data()), qint64(bucketCnt) * 4);
            ovw.close();
        }
    }
}

void writeRecordMeta(const BenchRecordSpec &spec)
{
    QDir().mkpath(spec.dirPath);
    QJsonObject acq;
    acq.insert(QStringLiteral("acq_mode"), 1); // continuous
    acq.insert(QStringLiteral("sample_rate_hz"), qint64(spec.sampleRate));
    acq.insert(QStringLiteral("channel_mask"), qint64(spec.channelMask));
    acq.insert(QStringLiteral("card_range"), 0);
    acq.insert(QStringLiteral("trigger_run"), false);

    QJsonObject timeObj;
    timeObj.insert(QStringLiteral("time_scale"), QStringLiteral("UTC"));
    timeObj.insert(QStringLiteral("time_source"), QStringLiteral("pc_sync"));
    timeObj.insert(QStringLiteral("start_iso"), QStringLiteral("2026-12-09T04:00:00.000000000Z"));

    const double k = VoltageConverter::makeK(5.0, 1.0, 0);
    QJsonArray channels;
    for (int ch = 0; ch < 32; ++ch) {
        if (!(spec.channelMask & (1u << ch))) continue;
        QJsonObject co;
        co.insert(QStringLiteral("ch"), ch);
        co.insert(QStringLiteral("range_code"), 5);
        co.insert(QStringLiteral("scale_v_per_lsb"), k);
        co.insert(QStringLiteral("offset_v"), 0.0);
        channels.append(co);
    }

    QJsonObject root;
    root.insert(QStringLiteral("schema_version"), 2);
    root.insert(QStringLiteral("record_id"), QString::number(spec.recordId));
    root.insert(QStringLiteral("acquisition"), acq);
    root.insert(QStringLiteral("time"), timeObj);
    root.insert(QStringLiteral("channels"), channels);

    QFile jf(QDir(spec.dirPath).filePath(QStringLiteral("record.json")));
    if (jf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        jf.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        jf.close();
    }

    const quint64 totalPts = quint64(spec.segCount) * quint64(spec.pointsPerSeg);
    QFile ef(QDir(spec.dirPath).filePath(QStringLiteral("record.end")));
    if (ef.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        uchar e[24]{};
        qToLittleEndian<quint64>(spec.recordId, e + 0);
        qToLittleEndian<qint32>(0, e + 8);
        qToLittleEndian<quint32>(spec.segCount, e + 12);
        qToLittleEndian<quint64>(totalPts, e + 16);
        ef.write(reinterpret_cast<const char *>(e), 24);
        ef.close();
    }
}

std::array<SerialDecoder::ChannelScaling, 32> makeScaling(const SmbRecordInfo &info)
{
    std::array<SerialDecoder::ChannelScaling, 32> sc{};
    for (int ch = 0; ch < 32; ++ch) {
        sc[ch].scale = info.channelScaleVPerLsb(ch);
        sc[ch].offset = info.channelOffsetV(ch);
    }
    return sc;
}

// Inject a synthetic SPI burst of `numWords` bytes starting at local offset `off`
void writeSpiBurst(std::vector<qint16> *ch, quint32 blkPts, quint32 off,
                   int numWords, int sclkPeriod, qint16 vHi, qint16 vLo, bool floatMiso)
{
    const int half = sclkPeriod / 2;
    const quint32 totalSamples = quint32(half + numWords * 8 * sclkPeriod + half);
    if (off + totalSamples >= blkPts) return;
    // CS active low
    for (quint32 i = off; i < off + totalSamples; ++i) ch[3][i] = vLo;
    for (int w = 0; w < numWords; ++w) {
        const quint8 mosiB = quint8((w * 37 + 0x5Au) & 0xFFu);
        const quint8 misoB = quint8((w * 19 + 0xA5u) & 0xFFu);
        for (int b = 0; b < 8; ++b) {
            const int bitMosi = (mosiB >> (7 - b)) & 1;
            const int bitMiso = (misoB >> (7 - b)) & 1;
            const quint32 t0 = off + quint32(half + (w * 8 + b) * sclkPeriod);
            for (int k = 0; k < half; ++k) ch[0][t0 + k] = vHi;
            for (int k = half; k < sclkPeriod; ++k) ch[0][t0 + k] = vLo;
            const quint32 dStart = (w == 0 && b == 0) ? off : (t0 - quint32(half));
            const quint32 dEnd = t0 + quint32(half);
            for (quint32 k = dStart; k < dEnd; ++k) {
                ch[1][k] = bitMosi ? vHi : vLo;
                if (!floatMiso) ch[2][k] = bitMiso ? vHi : vLo;
            }
        }
    }
}

// Inject synthetic UART bytes at `off` (pos/neg differential if diffMode)
void writeUartBurst(std::vector<qint16> *ch, quint32 blkPts, quint32 off,
                    int numBytes, int spb, qint16 vHi, qint16 vLo, bool diffMode)
{
    const quint32 needed = quint32((numBytes * 11 + 4) * spb);
    if (off + needed >= blkPts) return;
    quint32 cur = off;
    for (int bi = 0; bi < numBytes; ++bi) {
        const quint8 val = quint8(0x30 + (bi % 64));
        int bits[10];
        bits[0] = 0; // start
        for (int k = 0; k < 8; ++k) bits[1 + k] = (val >> k) & 1;
        bits[9] = 1; // stop
        for (int k = 0; k < 10; ++k) {
            for (int s = 0; s < spb; ++s) {
                if (diffMode) {
                    ch[0][cur] = bits[k] ? vHi : vLo;
                    ch[1][cur] = bits[k] ? vLo : vHi;
                } else {
                    ch[0][cur] = bits[k] ? vHi : vLo;
                }
                ++cur;
            }
        }
        cur += quint32(spb / 2);
    }
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QString root = (argc >= 2) ? QString::fromLocal8Bit(argv[1])
                                     : QDir::temp().filePath(QStringLiteral("wd_proto_bench_data"));
    const int segCount = (argc >= 3) ? qMax(1, std::atoi(argv[2])) : 4; // default 4 * 128 MiB = 512 MiB per test

    QDir().mkpath(root);
    const double k = VoltageConverter::makeK(5.0, 1.0, 0); // ±5V
    const qint16 code33 = qint16(qRound(3.3 / k));
    const qint16 code00 = 0;
    const qint16 codeMid = qint16(qRound(1.65 / k)); // exact deadzone for floating MISO test
    const qint16 codePos22 = qint16(qRound(2.75 / k));
    const qint16 codeNeg22 = qint16(qRound(0.55 / k));

    std::printf("===========================================================================\n");
    std::printf("  WD-Scope Protocol Full-Record Decode Benchmark (segCount=%d, %.0f MiB/case)\n",
                segCount, double(segCount) * 128.0);
    std::printf("===========================================================================\n");

    // -------------------------------------------------------------------------
    // Case 1: Sparse SPI (10% active segments, with .ovw) - 50 MS/s x 4ch
    // -------------------------------------------------------------------------
    {
        BenchRecordSpec spec;
        spec.dirPath = QDir(root).filePath(QStringLiteral("90001"));
        spec.recordId = 90001;
        spec.segCount = quint32(segCount);
        spec.writeOvw = true;
        if (!QFile::exists(QDir(spec.dirPath).filePath(QStringLiteral("record.end")))) {
            writeRecordMeta(spec);
            for (quint32 s = 0; s < spec.segCount; ++s) {
                const bool activeSeg = (s == 0 || s == spec.segCount - 1); // sparse!
                writeSegmentAndOvw(spec, s, quint64(s) * spec.pointsPerSeg,
                    [&](quint32 blkStart, quint32 cnt, std::vector<qint16> *ch) {
                        std::fill_n(ch[0].data(), cnt, code00); // SCLK idle low
                        std::fill_n(ch[1].data(), cnt, code00);
                        std::fill_n(ch[2].data(), cnt, code00);
                        std::fill_n(ch[3].data(), cnt, code33); // CS idle high
                        if (activeSeg && blkStart == 0) {
                            for (int b = 0; b < 4; ++b)
                                writeSpiBurst(ch, cnt, 4096u + quint32(b) * 65536u, 32, 20, code33, code00, false);
                        }
                    });
            }
        }
        const QVector<SmbRecordInfo> recs = listSmbRecords(spec.dirPath);
        const SmbReplayRecording rec = openSmbReplay(recs.first());
        SpiDecoderConfig cfg;
        cfg.enabled = true;
        cfg.sclkCh = 0; cfg.mosiCh = 1; cfg.misoCh = 2; cfg.csCh = 3;
        cfg.thresholdV = 1.65; cfg.hysteresisV = 0.20;
        QElapsedTimer t; t.start();
        const SpiDecodeResult res = SpiDecoder::decodeSmbRecording(rec, cfg, makeScaling(rec.info), 0.0);
        const double ms = double(t.nsecsElapsed()) / 1e6;
        const double mb = double(spec.segCount) * 128.0;
        std::printf("[B1] Sparse SPI (+ovw)       | %8.1f ms | %7.1f MB/s | txs=%d words=%d | rss=%.0fMB peak=%.0fMB\n",
                    ms, mb * 1000.0 / qMax(0.1, ms), res.transactions.size(), res.words.size(),
                    currentRssMb(), peakRssMb());
    }

    // -------------------------------------------------------------------------
    // Case 2: Dense Active-CS SPI (100% active CS long burst, 50 MS/s x 4ch, 500 kHz SCLK)
    // -------------------------------------------------------------------------
    {
        BenchRecordSpec spec;
        spec.dirPath = QDir(root).filePath(QStringLiteral("90002"));
        spec.recordId = 90002;
        spec.segCount = quint32(segCount);
        spec.writeOvw = true;
        if (!QFile::exists(QDir(spec.dirPath).filePath(QStringLiteral("record.end")))) {
            writeRecordMeta(spec);
            for (quint32 s = 0; s < spec.segCount; ++s) {
                writeSegmentAndOvw(spec, s, quint64(s) * spec.pointsPerSeg,
                    [&](quint32 /*blkStart*/, quint32 cnt, std::vector<qint16> *ch) {
                        std::fill_n(ch[0].data(), cnt, code00);
                        std::fill_n(ch[1].data(), cnt, code00);
                        std::fill_n(ch[2].data(), cnt, code00);
                        std::fill_n(ch[3].data(), cnt, code33);
                        // 8 long CS-active bursts per 1M block (~80% active CS duty cycle, 100 pts/sclk)
                        for (int b = 0; b < 8; ++b)
                            writeSpiBurst(ch, cnt, 1024u + quint32(b) * 120000u, 128, 100, code33, code00, false);
                    });
            }
        }
        const QVector<SmbRecordInfo> recs = listSmbRecords(spec.dirPath);
        const SmbReplayRecording rec = openSmbReplay(recs.first());
        SpiDecoderConfig cfg;
        cfg.enabled = true;
        cfg.sclkCh = 0; cfg.mosiCh = 1; cfg.misoCh = 2; cfg.csCh = 3;
        cfg.thresholdV = 1.65; cfg.hysteresisV = 0.20;
        QElapsedTimer t; t.start();
        const SpiDecodeResult res = SpiDecoder::decodeSmbRecording(rec, cfg, makeScaling(rec.info), 0.0);
        const double ms = double(t.nsecsElapsed()) / 1e6;
        const double mb = double(spec.segCount) * 128.0;
        std::printf("[B2] Dense Active-CS SPI     | %8.1f ms | %7.1f MB/s | txs=%d words=%d | rss=%.0fMB peak=%.0fMB\n",
                    ms, mb * 1000.0 / qMax(0.1, ms), res.transactions.size(), res.words.size(),
                    currentRssMb(), peakRssMb());
    }

    // -------------------------------------------------------------------------
    // Case 3: Floating MISO SPI (smaller 16 MiB case so baseline doesn't hang hours!)
    // -------------------------------------------------------------------------
    {
        BenchRecordSpec spec;
        spec.dirPath = QDir(root).filePath(QStringLiteral("90003"));
        spec.recordId = 90003;
        spec.segCount = 1;
        spec.pointsPerSeg = 2u * 1024u * 1024u; // 2M pts * 4ch * 2B = 16 MiB
        spec.blockPoints = 1024u * 1024u;
        spec.writeOvw = true;
        if (!QFile::exists(QDir(spec.dirPath).filePath(QStringLiteral("record.end")))) {
            writeRecordMeta(spec);
            writeSegmentAndOvw(spec, 0, 0,
                [&](quint32 /*blkStart*/, quint32 cnt, std::vector<qint16> *ch) {
                    std::fill_n(ch[0].data(), cnt, code00);
                    std::fill_n(ch[1].data(), cnt, code00);
                    std::fill_n(ch[2].data(), cnt, codeMid); // floating MISO in deadzone!
                    std::fill_n(ch[3].data(), cnt, code33);
                    for (int b = 0; b < 4; ++b)
                        writeSpiBurst(ch, cnt, 4096u + quint32(b) * 200000u, 32, 100, code33, code00, true);
                });
        }
        const QVector<SmbRecordInfo> recs = listSmbRecords(spec.dirPath);
        const SmbReplayRecording rec = openSmbReplay(recs.first());
        SpiDecoderConfig cfg;
        cfg.enabled = true;
        cfg.sclkCh = 0; cfg.mosiCh = 1; cfg.misoCh = 2; cfg.csCh = 3;
        cfg.thresholdV = 1.65; cfg.hysteresisV = 0.20;
        QElapsedTimer t; t.start();
        const SpiDecodeResult res = SpiDecoder::decodeSmbRecording(rec, cfg, makeScaling(rec.info), 0.0);
        const double ms = double(t.nsecsElapsed()) / 1e6;
        std::printf("[B3] Floating-MISO SPI (16M) | %8.1f ms | %7.1f MB/s | txs=%d words=%d | rss=%.0fMB peak=%.0fMB\n",
                    ms, 16.0 * 1000.0 / qMax(0.1, ms), res.transactions.size(), res.words.size(),
                    currentRssMb(), peakRssMb());
    }

    // -------------------------------------------------------------------------
    // Case 4: RS-485 Differential (A - B) UART (50 MS/s x 4ch, 500 kbps)
    // -------------------------------------------------------------------------
    {
        BenchRecordSpec spec;
        spec.dirPath = QDir(root).filePath(QStringLiteral("90004"));
        spec.recordId = 90004;
        spec.segCount = quint32(segCount);
        spec.writeOvw = true;
        if (!QFile::exists(QDir(spec.dirPath).filePath(QStringLiteral("record.end")))) {
            writeRecordMeta(spec);
            for (quint32 s = 0; s < spec.segCount; ++s) {
                writeSegmentAndOvw(spec, s, quint64(s) * spec.pointsPerSeg,
                    [&](quint32 /*blkStart*/, quint32 cnt, std::vector<qint16> *ch) {
                        std::fill_n(ch[0].data(), cnt, codePos22); // A=+2.75V
                        std::fill_n(ch[1].data(), cnt, codeNeg22); // B=+0.55V -> A-B=+2.2V (Mark)
                        std::fill_n(ch[2].data(), cnt, code00);
                        std::fill_n(ch[3].data(), cnt, code00);
                        for (int b = 0; b < 4; ++b)
                            writeUartBurst(ch, cnt, 4096u + quint32(b) * 200000u, 32, 100, codePos22, codeNeg22, true);
                    });
            }
        }
        const QVector<SmbRecordInfo> recs = listSmbRecords(spec.dirPath);
        const SmbReplayRecording rec = openSmbReplay(recs.first());
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::Rs485);
        cfg.differential = true;
        cfg.chA = 0; cfg.chB = 1;
        cfg.baudRate = 500000;
        cfg.thresholdV = 0.0; cfg.hysteresisV = 0.20;
        QElapsedTimer t; t.start();
        const SerialDecodeResult res = SerialDecoder::decodeSmbRecording(rec, cfg, makeScaling(rec.info), 0.0);
        const double ms = double(t.nsecsElapsed()) / 1e6;
        const double mb = double(spec.segCount) * 128.0;
        std::printf("[B4] RS-485 Diff UART (A-B)  | %8.1f ms | %7.1f MB/s | pkts=%d frames=%d | rss=%.0fMB peak=%.0fMB\n",
                    ms, mb * 1000.0 / qMax(0.1, ms), res.packets.size(), res.frames.size(),
                    currentRssMb(), peakRssMb());
    }

    // -------------------------------------------------------------------------
    // Case 5: Single-ended UART (50 MS/s x 4ch, 500 kbps, active every block)
    // -------------------------------------------------------------------------
    {
        BenchRecordSpec spec;
        spec.dirPath = QDir(root).filePath(QStringLiteral("90005"));
        spec.recordId = 90005;
        spec.segCount = quint32(segCount);
        spec.writeOvw = true;
        if (!QFile::exists(QDir(spec.dirPath).filePath(QStringLiteral("record.end")))) {
            writeRecordMeta(spec);
            for (quint32 s = 0; s < spec.segCount; ++s) {
                writeSegmentAndOvw(spec, s, quint64(s) * spec.pointsPerSeg,
                    [&](quint32 /*blkStart*/, quint32 cnt, std::vector<qint16> *ch) {
                        std::fill_n(ch[0].data(), cnt, code33);
                        std::fill_n(ch[1].data(), cnt, code00);
                        std::fill_n(ch[2].data(), cnt, code00);
                        std::fill_n(ch[3].data(), cnt, code00);
                        for (int b = 0; b < 4; ++b)
                            writeUartBurst(ch, cnt, 4096u + quint32(b) * 200000u, 32, 100, code33, code00, false);
                    });
            }
        }
        const QVector<SmbRecordInfo> recs = listSmbRecords(spec.dirPath);
        const SmbReplayRecording rec = openSmbReplay(recs.first());
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::UartTtl);
        cfg.chA = 0;
        cfg.baudRate = 500000;
        cfg.thresholdV = 1.65; cfg.hysteresisV = 0.20;
        QElapsedTimer t; t.start();
        const SerialDecodeResult res = SerialDecoder::decodeSmbRecording(rec, cfg, makeScaling(rec.info), 0.0);
        const double ms = double(t.nsecsElapsed()) / 1e6;
        const double mb = double(spec.segCount) * 128.0;
        std::printf("[B5] Single-Ended UART       | %8.1f ms | %7.1f MB/s | pkts=%d frames=%d | rss=%.0fMB peak=%.0fMB\n",
                    ms, mb * 1000.0 / qMax(0.1, ms), res.packets.size(), res.frames.size(),
                    currentRssMb(), peakRssMb());
    }

    return 0;
}
