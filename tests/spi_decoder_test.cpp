#include "serial_decoder.h"
#include "smb_record_reader.h"
#include "spi_decoder.h"
#include "voltageconverter.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QVector>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

int g_passCount = 0;
int g_failCount = 0;

void checkImpl(bool cond, const char *expr, const char *file, int line)
{
    if (cond) {
        ++g_passCount;
    } else {
        ++g_failCount;
        std::fprintf(stderr, "[FAIL] %s:%d: %s\n", file, line, expr);
    }
}

#define CHECK(expr) checkImpl((expr), #expr, __FILE__, __LINE__)

void assertWordEqual(const SpiDecodedWord &a, const SpiDecodedWord &b)
{
    CHECK(a.transactionId == b.transactionId);
    CHECK(a.startSample == b.startSample);
    CHECK(a.endSample == b.endSample);
    CHECK(std::abs(a.startTimeMs - b.startTimeMs) < 1e-12);
    CHECK(std::abs(a.endTimeMs - b.endTimeMs) < 1e-12);
    CHECK(a.hasMosi == b.hasMosi);
    CHECK(a.mosiValue == b.mosiValue);
    CHECK(a.hasMiso == b.hasMiso);
    CHECK(a.misoValue == b.misoValue);
    CHECK(a.bitCount == b.bitCount);
    CHECK(a.incompleteWord == b.incompleteWord);
    CHECK(a.clkGlitchWarning == b.clkGlitchWarning);
}

void assertTxEqual(const SpiDecodedTransaction &a, const SpiDecodedTransaction &b)
{
    CHECK(a.transactionId == b.transactionId);
    CHECK(a.startSample == b.startSample);
    CHECK(a.endSample == b.endSample);
    CHECK(std::abs(a.startTimeMs - b.startTimeMs) < 1e-12);
    CHECK(std::abs(a.endTimeMs - b.endTimeMs) < 1e-12);
    CHECK(a.firstWordIdx == b.firstWordIdx);
    CHECK(a.wordCount == b.wordCount);
    CHECK(a.errorCount == b.errorCount);
    CHECK(a.mosiHexText == b.mosiHexText);
    CHECK(a.misoHexText == b.misoHexText);
    CHECK(a.mosiAsciiText == b.mosiAsciiText);
    CHECK(a.misoAsciiText == b.misoAsciiText);
    CHECK(a.statusText == b.statusText);
}

SpiDecoderConfig baseSpiCfg()
{
    SpiDecoderConfig cfg;
    cfg.enabled = true;
    cfg.sclkCh = 0;
    cfg.mosiCh = 1;
    cfg.misoCh = 2;
    cfg.csCh = 3;
    cfg.cpol = 0;
    cfg.cpha = 0;
    cfg.wordBits = 8;
    cfg.bitOrder = SerialBitOrder::MsbFirst;
    cfg.csActiveLow = true;
    cfg.idleTimeoutUs = 10.0;
    cfg.thresholdV = 1.65;
    cfg.hysteresisV = 0.20;
    return cfg;
}

void testSpiModes0To3()
{
    std::printf("[Test] SPI Mode 0 / 1 / 2 / 3...\n");
    QVector<SpiDecoder::SpiSynthTransaction> txs(2);
    txs[0].mosiWords = {0x57u, 0x44u, 0xA5u, 0x00u};
    txs[0].misoWords = {0x9Fu, 0xEFu, 0x40u, 0x18u};
    txs[1].mosiWords = {0xFFu, 0x01u, 0x80u};
    txs[1].misoWords = {0x12u, 0x34u, 0x56u};

    const double sampleRate = 10000000.0;
    const double sclkHz = 1000000.0;

    for (int mode = 0; mode < 4; ++mode) {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.setSpiMode(mode);

        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, miso, cs);

        CHECK(res.valid);
        CHECK(res.transactions.size() == 2);
        CHECK(res.words.size() == 7);
        CHECK(res.totalErrorWords() == 0);
        CHECK(std::abs(res.measuredSclkHz - sclkHz) < 50000.0);
        CHECK(std::abs(res.samplesPerSclk - 10.0) < 0.5);

        int wi = 0;
        for (int ti = 0; ti < txs.size(); ++ti) {
            CHECK(res.transactions.at(ti).wordCount == txs.at(ti).mosiWords.size());
            for (int k = 0; k < txs.at(ti).mosiWords.size(); ++k) {
                const auto &w = res.words.at(wi++);
                CHECK(w.transactionId == ti);
                CHECK(w.hasMosi && w.mosiValue == txs.at(ti).mosiWords.at(k));
                CHECK(w.hasMiso && w.misoValue == txs.at(ti).misoWords.at(k));
                CHECK(w.endSample > w.startSample);
            }
        }
        for (int i = 1; i < res.words.size(); ++i)
            CHECK(res.words.at(i - 1).endTimeMs <= res.words.at(i).startTimeMs);
    }
}

void testWordBitsAndBitOrders()
{
    std::printf("[Test] Word bits (8/12/16/24/32) & MSB/LSB...\n");
    const int bitWidths[] = {8, 12, 16, 24, 32};
    const SerialBitOrder orders[] = {SerialBitOrder::MsbFirst, SerialBitOrder::LsbFirst};
    const double sampleRate = 20000000.0;
    const double sclkHz = 2000000.0;

    for (int bits : bitWidths) {
        const quint32 mask = (bits == 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
        QVector<SpiDecoder::SpiSynthTransaction> txs(1);
        txs[0].mosiWords = {0xA55A1234u & mask, 0xDEADBEEFu & mask, 0x00000001u & mask};
        txs[0].misoWords = {0x5AA5F00Du & mask, 0xCAFEBABEu & mask, 0x80000000u & mask};

        for (SerialBitOrder order : orders) {
            SpiDecoderConfig cfg = baseSpiCfg();
            cfg.setSpiMode(3);
            cfg.wordBits = bits;
            cfg.bitOrder = order;

            QVector<double> sclk, mosi, miso, cs;
            SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
            const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, miso, cs);

            CHECK(res.valid);
            CHECK(res.transactions.size() == 1);
            CHECK(res.words.size() == 3);
            CHECK(res.totalErrorWords() == 0);
            for (int i = 0; i < 3; ++i) {
                CHECK(res.words.at(i).bitCount == bits);
                CHECK(res.words.at(i).mosiValue == txs[0].mosiWords.at(i));
                CHECK(res.words.at(i).misoValue == txs[0].misoWords.at(i));
            }
        }
    }
}

void testTopologiesCsAndNoCsTimeout()
{
    std::printf("[Test] Full-duplex, MOSI-only, MISO-only, CS active high, CS-less timeout...\n");
    const double sampleRate = 10000000.0;
    const double sclkHz = 1000000.0;

    QVector<SpiDecoder::SpiSynthTransaction> txs(2);
    txs[0].mosiWords = {0x11u, 0x22u};
    txs[0].misoWords = {0x33u, 0x44u};
    txs[1].mosiWords = {0x55u, 0x66u};
    txs[1].misoWords = {0x77u, 0x88u};

    // MOSI only
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.misoCh = -1;
        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, {}, cs);
        CHECK(res.valid && res.words.size() == 4 && res.transactions.size() == 2);
        CHECK(res.words.at(0).hasMosi && !res.words.at(0).hasMiso);
        CHECK(res.words.at(0).mosiValue == 0x11u && res.words.at(3).mosiValue == 0x66u);
        CHECK(res.words.at(0).formatMiso(SerialDisplayRadix::Hex, 8) == QStringLiteral("-"));
    }

    // MISO only
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.mosiCh = -1;
        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, {}, miso, cs);
        CHECK(res.valid && res.words.size() == 4 && res.transactions.size() == 2);
        CHECK(!res.words.at(0).hasMosi && res.words.at(0).hasMiso);
        CHECK(res.words.at(0).misoValue == 0x33u && res.words.at(3).misoValue == 0x88u);
        CHECK(res.words.at(0).formatMosi(SerialDisplayRadix::Hex, 8) == QStringLiteral("-"));
    }

    // CS Active High
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.csActiveLow = false;
        cfg.setSpiMode(2);
        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, miso, cs);
        CHECK(res.valid && res.words.size() == 4 && res.transactions.size() == 2);
        CHECK(res.words.at(0).mosiValue == 0x11u && res.words.at(2).misoValue == 0x77u);
    }

    // No-CS idle timeout framing (including sub-microsecond 0.5 us at 125 MHz / 10 MHz)
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.csCh = -1;
        cfg.idleTimeoutUs = 0.5;
        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, 10000000.0, 125000000.0, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, 125000000.0, 0.0, sclk, mosi, miso, {});
        CHECK(res.valid);
        CHECK(res.transactions.size() == 2);
        CHECK(res.words.size() == 4);
        CHECK(res.words.at(0).transactionId == 0 && res.words.at(1).transactionId == 0);
        CHECK(res.words.at(2).transactionId == 1 && res.words.at(3).transactionId == 1);
        CHECK(res.words.at(0).mosiValue == 0x11u && res.words.at(3).misoValue == 0x88u);
    }
}

void testPerChannelThreshGlitchAndIncompleteWord()
{
    std::printf("[Test] Per-channel threshold (1.8V/3.3V), glitch filter, incomplete word...\n");
    const double sampleRate = 10000000.0;
    const double sclkHz = 1000000.0;

    // 1.8V SCLK + 3.3V MOSI/MISO/CS + 1-sample spike glitch
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.perChannelThreshold = true;
        cfg.sclkThreshV = 0.90;
        cfg.mosiThreshV = 1.65;
        cfg.misoThreshV = 1.65;
        cfg.csThreshV = 1.65;
        cfg.hysteresisV = 0.15;

        QVector<SpiDecoder::SpiSynthTransaction> txs(1);
        txs[0].mosiWords = {0xA5u, 0x5Au, 0x3Cu};
        txs[0].misoWords = {0x12u, 0x34u, 0x56u};

        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs,
                                           true, 3.3, 0.0, 1.8);

        double sclkHyst = 0.0;
        const double estSclkT = SpiDecoder::estimateThreshold(sclk, &sclkHyst);
        CHECK(std::abs(estSclkT - 0.90) < 0.05);
        CHECK(sclkHyst > 0.05 && sclkHyst < 0.30);

        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, miso, cs);
        CHECK(res.valid);
        CHECK(res.transactions.size() == 1);
        CHECK(res.words.size() == 3);
        CHECK(res.totalErrorWords() == 0);
        CHECK(res.words.at(0).mosiValue == 0xA5u);
        CHECK(res.words.at(1).mosiValue == 0x5Au);
        CHECK(res.words.at(2).mosiValue == 0x3Cu);
        CHECK(res.words.at(0).misoValue == 0x12u);
        CHECK(res.words.at(2).misoValue == 0x56u);
    }

    // CS early release incomplete word (MSB-first and LSB-first)
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.bitOrder = SerialBitOrder::MsbFirst;
        QVector<SpiDecoder::SpiSynthTransaction> txs(1);
        txs[0].mosiWords = {0xAAu, 0xB8u}; // top 5 bits of 0xB8 (1011_1000) => 10111 = 0x17
        txs[0].misoWords = {0x55u, 0x60u}; // top 5 bits of 0x60 (0110_0000) => 01100 = 0x0C
        txs[0].truncateLastWordBits = 5;

        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, miso, cs);

        CHECK(res.valid && res.transactions.size() == 1 && res.words.size() == 2);
        CHECK(!res.words.at(0).incompleteWord && res.words.at(0).mosiValue == 0xAAu);
        CHECK(res.words.at(1).incompleteWord);
        CHECK(res.words.at(1).bitCount == 5);
        CHECK(res.words.at(1).mosiValue == 0x17u);
        CHECK(res.words.at(1).misoValue == 0x0Cu);
        CHECK(res.transactions.at(0).errorCount == 1);
        CHECK(res.totalErrorWords() == 1);
    }
    {
        SpiDecoderConfig cfg = baseSpiCfg();
        cfg.bitOrder = SerialBitOrder::LsbFirst;
        QVector<SpiDecoder::SpiSynthTransaction> txs(1);
        txs[0].mosiWords = {0x42u, 0xF3u}; // low 5 bits of 0xF3 => 0x13
        txs[0].misoWords = {0x24u, 0xE5u}; // low 5 bits of 0xE5 => 0x05
        txs[0].truncateLastWordBits = 5;

        QVector<double> sclk, mosi, miso, cs;
        SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs);
        const SpiDecodeResult res = SpiDecoder::decodeBuffer(cfg, sampleRate, 0.0, sclk, mosi, miso, cs);

        CHECK(res.valid && res.words.size() == 2);
        CHECK(res.words.at(1).incompleteWord && res.words.at(1).bitCount == 5);
        CHECK(res.words.at(1).mosiValue == 0x13u);
        CHECK(res.words.at(1).misoValue == 0x05u);
    }
}

void testChunkedFeedEquivalence()
{
    std::printf("[Test] Chunked feed() (1, 7, 63) vs decodeBuffer() exact equality...\n");
    SpiDecoderConfig cfg = baseSpiCfg();
    cfg.setSpiMode(1);
    cfg.wordBits = 16;

    QVector<SpiDecoder::SpiSynthTransaction> txs(3);
    txs[0].mosiWords = {0x1234u, 0xABCDu};
    txs[0].misoWords = {0x4321u, 0xDCBAu};
    txs[1].mosiWords = {0xBEEFu};
    txs[1].misoWords = {0xCAFEu};
    txs[1].truncateLastWordBits = 11;
    txs[2].mosiWords = {0x00FFu, 0xFF00u, 0x5A5Au};
    txs[2].misoWords = {0xAA55u, 0x55AAu, 0x0F0Fu};

    const double sampleRate = 125000000.0;
    const double sclkHz = 10000000.0;
    QVector<double> sclk, mosi, miso, cs;
    SpiDecoder::synthesizeTestWaveform(cfg, txs, sclkHz, sampleRate, sclk, mosi, miso, cs, true);

    const SpiDecodeResult full = SpiDecoder::decodeBuffer(cfg, sampleRate, -0.05, sclk, mosi, miso, cs);

    const int chunkSizes[] = {1, 7, 63};
    for (int csSz : chunkSizes) {
        SpiBusStreamDecoder stream;
        stream.begin(cfg, sampleRate, -0.05);
        for (int off = 0; off < sclk.size(); off += csSz) {
            const int n = qMin(csSz, sclk.size() - off);
            stream.feed(sclk.constData() + off,
                        mosi.constData() + off,
                        miso.constData() + off,
                        cs.constData() + off,
                        n, quint64(off));
        }
        stream.finish();
        SpiDecodeResult chunked;
        chunked.words = stream.takeWords();
        chunked.transactions = stream.takeTransactions();
        stream.fillResultMeta(chunked);

        CHECK(chunked.words.size() == full.words.size());
        CHECK(chunked.transactions.size() == full.transactions.size());
        CHECK(std::abs(chunked.measuredSclkHz - full.measuredSclkHz) < 1e-6);
        CHECK(std::abs(chunked.samplesPerSclk - full.samplesPerSclk) < 1e-9);
        for (int i = 0; i < qMin(chunked.words.size(), full.words.size()); ++i)
            assertWordEqual(chunked.words.at(i), full.words.at(i));
        for (int i = 0; i < qMin(chunked.transactions.size(), full.transactions.size()); ++i)
            assertTxEqual(chunked.transactions.at(i), full.transactions.at(i));
    }
}

void testFormattingAndRawCapture()
{
    std::printf("[Test] Formatting (ns/us/ms/s/epoch) & decodeRawCapture...\n");
    CHECK(SpiDecoder::formatTimestampMs(0.0) == QStringLiteral("0.000 µs"));
    CHECK(SpiDecoder::formatTimestampMs(0.000120) == QStringLiteral("120.0 ns"));
    CHECK(SpiDecoder::formatTimestampMs(0.025) == QStringLiteral("25.000 µs"));
    CHECK(SpiDecoder::formatTimestampMs(12.3456) == QStringLiteral("12.3456 ms"));
    CHECK(SpiDecoder::formatTimestampMs(1500.0) == QStringLiteral("1.500000 s"));
    CHECK(SpiDecoder::formatTimestampMs(0.001234, 1796050800000000000LL).endsWith(QStringLiteral(".000.001.234")));
    CHECK(SpiDecoder::formatTimestampMs(1.234567, 1796050800000000000LL).endsWith(QStringLiteral(".001.234.567")));

    CHECK(SpiDecoder::formatValue(0x41u, SerialDisplayRadix::Ascii, 8) == QStringLiteral("'A'"));
    CHECK(SpiDecoder::formatValue(0x0Au, SerialDisplayRadix::Hex, 8) == QStringLiteral("0A"));
    CHECK(SpiDecoder::formatValue(0x0Au, SerialDisplayRadix::Bin, 4) == QStringLiteral("1010"));

    // Raw qint16 capture test
    SpiDecoderConfig cfg = baseSpiCfg();
    QVector<SpiDecoder::SpiSynthTransaction> txs(1);
    txs[0].mosiWords = {0x57u, 0x44u};
    txs[0].misoWords = {0x4Fu, 0x4Bu};
    QVector<double> sclk, mosi, miso, cs;
    SpiDecoder::synthesizeTestWaveform(cfg, txs, 100000.0, 1000000.0, sclk, mosi, miso, cs);

    ChannelConditionParams cp;
    cp.rangeVpp = 5.0;
    cp.cardRange = 0;
    cp.sampleRate = 1000000.0;
    const double k = ScopeDsp::effectiveScale(cp);
    auto toRaw = [&](const QVector<double> &v) {
        SpiDecoder::RawChannelInput in;
        in.cparams = cp;
        in.samples.resize(v.size());
        for (int i = 0; i < v.size(); ++i)
            in.samples[i] = static_cast<qint16>(qRound(v.at(i) / k));
        return in;
    };
    const SpiDecodeResult rawRes = SpiDecoder::decodeRawCapture(
        cfg, 1000000.0, 0.0, toRaw(sclk), toRaw(mosi), toRaw(miso), toRaw(cs));
    CHECK(rawRes.valid && rawRes.words.size() == 2);
    CHECK(rawRes.words.at(0).mosiValue == 0x57u && rawRes.words.at(1).misoValue == 0x4Bu);
    CHECK(rawRes.words.at(0).asciiPairText(8) == QStringLiteral("W | O"));

    // Config helpers & edge cases: CS already active at sample 0 & active at EOF
    CHECK(cfg.requiredChannelMask() == 0x0Fu);
    CHECK(cfg.isChannelConfigValid());
    {
        SpiDecoderConfig minOs = baseSpiCfg();
        QVector<SpiDecoder::SpiSynthTransaction> txsOs(1);
        txsOs[0].mosiWords = {0x5Au, 0xA5u};
        txsOs[0].misoWords = {0xA5u, 0x5Au};
        QVector<double> sclk2, mosi2, miso2, cs2;
        SpiDecoder::synthesizeTestWaveform(minOs, txsOs, 1000000.0, 4000000.0, sclk2, mosi2, miso2, cs2);
        const SpiDecodeResult resOs = SpiDecoder::decodeBuffer(minOs, 4000000.0, 0.0, sclk2, mosi2, miso2, cs2);
        CHECK(resOs.valid && resOs.words.size() == 2 && resOs.totalErrorWords() == 0);
        CHECK(resOs.words.at(0).mosiValue == 0x5Au && resOs.words.at(1).misoValue == 0x5Au);
        CHECK(std::abs(resOs.samplesPerSclk - 4.0) < 0.01);
    }
    {
        // Trim lead/trail so CS is active at sample 0 and still active at EOF with partial word
        SpiDecoderConfig edgeCfg = baseSpiCfg();
        QVector<SpiDecoder::SpiSynthTransaction> txsEdge(1);
        txsEdge[0].mosiWords = {0x5Au, 0xC0u};
        txsEdge[0].misoWords = {0x33u, 0x80u};
        txsEdge[0].truncateLastWordBits = 3;
        QVector<double> sclk3, mosi3, miso3, cs3;
        SpiDecoder::synthesizeTestWaveform(edgeCfg, txsEdge, 100000.0, 1000000.0, sclk3, mosi3, miso3, cs3);
        // Find CS active span and trim off outer idle regions
        int firstActive = -1, lastActive = -1;
        for (int i = 0; i < cs3.size(); ++i) {
            if (cs3.at(i) < 1.65) {
                if (firstActive < 0) firstActive = i;
                lastActive = i;
            }
        }
        CHECK(firstActive > 0 && lastActive > firstActive);
        const int trimmedLen = lastActive - firstActive + 1;
        const SpiDecodeResult edgeRes = SpiDecoder::decodeBuffer(
            edgeCfg, 1000000.0, 0.0,
            sclk3.mid(firstActive, trimmedLen),
            mosi3.mid(firstActive, trimmedLen),
            miso3.mid(firstActive, trimmedLen),
            cs3.mid(firstActive, trimmedLen));
        CHECK(edgeRes.valid && edgeRes.transactions.size() == 1 && edgeRes.words.size() == 2);
        CHECK(edgeRes.words.at(0).mosiValue == 0x5Au);
        CHECK(edgeRes.words.at(1).incompleteWord && edgeRes.words.at(1).bitCount == 3);
        CHECK(edgeRes.words.at(1).mosiValue == 0x06u); // top 3 bits of 0xC0 (1100_0000) = 110
    }
}

void testSerialRegression()
{
    std::printf("[Test] SerialDecoder (UART/RS-232/RS-485/RS-422) regression...\n");
    const QByteArray txPayload("WD6522!");
    const QByteArray rxPayload("ACK_OK!");

    // UART TTL
    {
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::UartTtl);
        cfg.baudRate = 115200;
        QVector<double> a, b, ra, rb;
        SerialDecoder::synthesizeTestWaveform(SerialProtocol::UartTtl, txPayload, {}, cfg.baudRate,
                                              2000000.0, SerialParity::None, 1.0, a, b, ra, rb);
        const SerialDecodeResult res = SerialDecoder::decodeBuffer(cfg, 2000000.0, 0.0, a);
        CHECK(res.valid && res.frames.size() == txPayload.size());
        for (int i = 0; i < txPayload.size(); ++i)
            CHECK(res.frames.at(i).value == static_cast<quint8>(txPayload.at(i)));
    }

    // RS-232 with injected errors
    {
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::Rs232);
        cfg.baudRate = 9600;
        cfg.parity = SerialParity::Even;
        QVector<double> a, b, ra, rb;
        SerialDecoder::synthesizeTestWaveform(SerialProtocol::Rs232, txPayload, {}, cfg.baudRate,
                                              200000.0, SerialParity::Even, 1.0, a, b, ra, rb,
                                              false, true, true);
        const SerialDecodeResult res = SerialDecoder::decodeBuffer(cfg, 200000.0, 0.0, a);
        CHECK(res.valid && res.frames.size() == txPayload.size());
        CHECK(res.frames.at(0).parityError);
        CHECK(res.frames.at(1).framingError);
        CHECK(res.totalErrorFrames() == 2);
    }

    // RS-485 differential + High-Z noise
    {
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::Rs485);
        cfg.differential = true;
        cfg.baudRate = 115200;
        QVector<double> a, b, ra, rb;
        SerialDecoder::synthesizeTestWaveform(SerialProtocol::Rs485, txPayload, {}, cfg.baudRate,
                                              2000000.0, SerialParity::None, 1.0, a, b, ra, rb, true);
        const SerialDecodeResult res = SerialDecoder::decodeBuffer(cfg, 2000000.0, 0.0, a, b);
        CHECK(res.valid && res.frames.size() == txPayload.size() && res.totalErrorFrames() == 0);
    }

    // RS-422 full duplex
    {
        SerialDecoderConfig cfg;
        cfg.enabled = true;
        cfg.applyProtocolPreset(SerialProtocol::Rs422);
        cfg.differential = true;
        cfg.enableRx = true;
        cfg.baudRate = 115200;
        QVector<double> a, b, ra, rb;
        SerialDecoder::synthesizeTestWaveform(SerialProtocol::Rs422, txPayload, rxPayload, cfg.baudRate,
                                              2000000.0, SerialParity::None, 1.0, a, b, ra, rb);
        const SerialDecodeResult res = SerialDecoder::decodeBuffer(cfg, 2000000.0, 0.0, a, b, ra, rb);
        CHECK(res.valid && res.frames.size() == txPayload.size() + rxPayload.size());
        CHECK(res.totalErrorFrames() == 0);
    }
}

std::array<SpiDecoder::ChannelScaling, 32> makeScalingFromRecord(const SmbRecordInfo &info)
{
    std::array<SpiDecoder::ChannelScaling, 32> scaling{};
    for (int ch = 0; ch < 32; ++ch) {
        const quint8 code = info.rangeCodes[ch] ? info.rangeCodes[ch] : 5;
        scaling[ch].scale = VoltageConverter::makeK(
            VoltageConverter::nominalRangeForCode(code), 1.0, info.cardRange);
    }
    return scaling;
}

void testSmbSimRecordings(const QString &dataRoot)
{
    std::printf("[Test] Simulated SMB recordings (1M_6522 & 125M_7104)...\n");

    // 1) 1 MS/s 6522 simulated SMB record
    {
        const QString dir1M = QDir(dataRoot).filePath(QStringLiteral("spi_sim_1M_6522"));
        const QVector<SmbRecordInfo> recs = listSmbRecords(dir1M);
        CHECK(recs.size() == 1);
        if (!recs.isEmpty()) {
            const SmbReplayRecording replay = openSmbReplay(recs.first());
            CHECK(replay.error.isEmpty());
            CHECK(replay.complete);
            CHECK(replay.info.sampleRate == 1000000u);
            CHECK(replay.info.channelMask == 0x0Fu);

            SpiDecoderConfig cfg = baseSpiCfg();
            const double trigMs = double(replay.info.triggerPoint) * 1000.0 / double(replay.info.sampleRate);
            const SpiDecodeResult res = SpiDecoder::decodeSmbRecording(
                replay, cfg, makeScalingFromRecord(replay.info), trigMs);

            CHECK(res.valid);
            CHECK(res.transactions.size() == 4);
            CHECK(res.words.size() == 17);
            CHECK(res.totalErrorWords() == 1);
            CHECK(res.transactions.at(0).mosiAsciiText == QStringLiteral("WD6522"));
            CHECK(res.transactions.at(0).misoHexText == QStringLiteral("A1 B2 C3 D4 E5 F6"));
            CHECK(res.transactions.at(3).errorCount == 1);
            CHECK(res.words.last().incompleteWord);
            CHECK(res.words.last().bitCount == 5);
            CHECK(res.words.last().mosiValue == 0x15u);
            CHECK(res.words.last().misoValue == 0x0Au);
            std::printf("  [1M_6522] txs=%d words=%d errors=%d measuredSclk=%.1f Hz (%.2f pts/clk)\n",
                        res.transactions.size(), res.words.size(), res.totalErrorWords(),
                        res.measuredSclkHz, res.samplesPerSclk);
        }
    }

    // 2) 125 MS/s 7104 multi-segment cross-boundary simulated SMB record
    {
        const QString dir125M = QDir(dataRoot).filePath(QStringLiteral("spi_sim_125M_7104"));
        const QVector<SmbRecordInfo> recs = listSmbRecords(dir125M);
        CHECK(recs.size() == 1);
        if (!recs.isEmpty()) {
            const SmbReplayRecording replay = openSmbReplay(recs.first());
            CHECK(replay.error.isEmpty());
            CHECK(replay.complete);
            CHECK(replay.info.sampleRate == 125000000u);
            CHECK(replay.segments.size() >= 3);

            SpiDecoderConfig cfg = baseSpiCfg();
            const double trigMs = double(replay.info.triggerPoint) * 1000.0 / double(replay.info.sampleRate);
            QVector<int> progressPcts;
            const SpiDecodeResult res = SpiDecoder::decodeSmbRecording(
                replay, cfg, makeScalingFromRecord(replay.info), trigMs, nullptr,
                [&](int pct) { progressPcts.append(pct); });

            CHECK(res.valid);
            CHECK(!progressPcts.isEmpty() && progressPcts.last() == 100);
            CHECK(res.transactions.size() == 4);
            CHECK(res.words.size() == 20);
            CHECK(res.totalErrorWords() == 0);
            CHECK(std::abs(res.measuredSclkHz - 10000000.0) < 200000.0);
            CHECK(std::abs(res.samplesPerSclk - 12.5) < 0.25);

            // Verify at least one transaction crosses segment boundaries
            int crossSegTxCount = 0;
            for (const auto &tx : res.transactions) {
                int firstSeg = -1, lastSeg = -1;
                for (int si = 0; si < replay.segments.size(); ++si) {
                    const auto &seg = replay.segments.at(si);
                    const quint64 segEnd = seg.firstPoint + seg.pointCount;
                    if (tx.startSample >= seg.firstPoint && tx.startSample < segEnd)
                        firstSeg = si;
                    if (tx.endSample > seg.firstPoint && tx.endSample <= segEnd)
                        lastSeg = si;
                }
                if (firstSeg >= 0 && lastSeg > firstSeg) {
                    ++crossSegTxCount;
                    std::printf("  [125M_7104 CrossSeg] tx#%d seg[%d->%d] samples=[%llu..%llu] MOSI=\"%s\" MISO=\"%s\"\n",
                                tx.transactionId, firstSeg, lastSeg,
                                static_cast<unsigned long long>(tx.startSample),
                                static_cast<unsigned long long>(tx.endSample),
                                qPrintable(tx.mosiHexText), qPrintable(tx.misoHexText));
                }
            }
            CHECK(crossSegTxCount >= 1);
            CHECK(res.transactions.at(0).mosiAsciiText == QStringLiteral("WD7104"));
            CHECK(res.transactions.at(1).mosiAsciiText == QStringLiteral("SPI125M!"));
            CHECK(res.transactions.at(1).misoAsciiText == QStringLiteral("EDGE_OK!"));
            std::printf("  [125M_7104] segs=%d txs=%d words=%d crossSegTxs=%d measuredSclk=%.3f MHz (%.2f pts/clk)\n",
                        replay.segments.size(), res.transactions.size(), res.words.size(),
                        crossSegTxCount, res.measuredSclkHz / 1e6, res.samplesPerSclk);

            // Verify cancellation path
            std::atomic_bool cancelFlag(true);
            const SpiDecodeResult cancelled = SpiDecoder::decodeSmbRecording(
                replay, cfg, makeScalingFromRecord(replay.info), trigMs, &cancelFlag);
            CHECK(!cancelled.valid);
        }
    }
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    QString dataRoot;
    const QStringList args = app.arguments();
    if (args.size() >= 2) {
        dataRoot = args.at(1);
    } else {
        const QString cand1 = QDir::current().absoluteFilePath(QStringLiteral("../data"));
        const QString cand2 = QDir::current().absoluteFilePath(QStringLiteral("data"));
        const QFileInfo thisFile(QString::fromLocal8Bit(__FILE__));
        const QString cand3 = QDir(thisFile.absolutePath()).absoluteFilePath(QStringLiteral("../../data"));
        if (QDir(cand1).exists(QStringLiteral("spi_sim_1M_6522")))
            dataRoot = cand1;
        else if (QDir(cand2).exists(QStringLiteral("spi_sim_1M_6522")))
            dataRoot = cand2;
        else
            dataRoot = cand3;
    }

    testSpiModes0To3();
    testWordBitsAndBitOrders();
    testTopologiesCsAndNoCsTimeout();
    testPerChannelThreshGlitchAndIncompleteWord();
    testChunkedFeedEquivalence();
    testFormattingAndRawCapture();
    testSerialRegression();
    testSmbSimRecordings(dataRoot);

    std::printf("\nSummary: %d checks passed, %d failed.\n", g_passCount, g_failCount);
    return (g_failCount == 0) ? 0 : 1;
}
