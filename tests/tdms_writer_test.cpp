#include "tdms_reader.h"
#include "tdms_writer.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QVector>
#include <QtEndian>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

int g_passCount = 0;
int g_failCount = 0;

void checkImpl(bool cond, const char *expr, int line, const QString &detail = QString())
{
    if (cond) {
        ++g_passCount;
    } else {
        ++g_failCount;
        std::fprintf(stderr,
                     "[FAIL] line %d: %s%s\n",
                     line,
                     expr,
                     detail.isEmpty() ? "" : qPrintable(QStringLiteral(" (%1)").arg(detail)));
    }
}

#define CHECK(expr) checkImpl((expr), #expr, __LINE__)
#define CHECK_MSG(expr, msg) checkImpl((expr), #expr, __LINE__, (msg))

void testNiTimestampConversions()
{
    // 1. Unix epoch 1970-01-01 00:00:00.000000000 UTC
    {
        const TdmsNiTimestamp ts = TdmsWriter::unixUtcNsToNiTimestamp(0LL);
        CHECK(ts.seconds == 2082844800LL);
        CHECK(ts.fractions == 0ULL);
        CHECK(TdmsWriter::niTimestampToUnixUtcNs(ts) == 0LL);
    }

    // 2. Exact half-second: 0.5 s => fractions = 2^63 = 0x8000000000000000
    {
        const TdmsNiTimestamp ts = TdmsWriter::unixUtcNsToNiTimestamp(500000000LL);
        CHECK(ts.seconds == 2082844800LL);
        CHECK(ts.fractions == (1ULL << 63));
        CHECK(TdmsWriter::niTimestampToUnixUtcNs(ts) == 500000000LL);
    }

    // 3. 2026 nanosecond timestamp: 1796050800123456789
    {
        const qint64 t2026 = 1796050800123456789LL;
        const TdmsNiTimestamp ts = TdmsWriter::unixUtcNsToNiTimestamp(t2026);
        CHECK(ts.seconds == 1796050800LL + 2082844800LL);
        const qint64 rt = TdmsWriter::niTimestampToUnixUtcNs(ts);
        const qint64 errNs = std::llabs(rt - t2026);
        CHECK_MSG(errNs <= 1LL,
                  QStringLiteral("rt=%1 expected=%2 errNs=%3").arg(rt).arg(t2026).arg(errNs));
    }

    // 4. Edge nanosecond values across positive and negative Unix epochs
    const qint64 samples[] = {
        1LL,
        999999999LL,
        -1LL,                    // 1969-12-31 23:59:59.999999999 UTC
        -500000000LL,            // 1969-12-31 23:59:59.500000000 UTC
        -1000000000LL,           // 1969-12-31 23:59:59.000000000 UTC
        -1000000001LL,           // 1969-12-31 23:59:58.999999999 UTC
        1796050800000000001LL,
        1796050800999999999LL,
        1796050800333333333LL
    };
    for (qint64 t : samples) {
        const TdmsNiTimestamp ts = TdmsWriter::unixUtcNsToNiTimestamp(t);
        const qint64 rt = TdmsWriter::niTimestampToUnixUtcNs(ts);
        const qint64 errNs = std::llabs(rt - t);
        CHECK_MSG(errNs <= 1LL,
                  QStringLiteral("t=%1 rt=%2 errNs=%3").arg(t).arg(rt).arg(errNs));
    }

    // 5. Negative epoch -1 ns must floor to unixSec = -1, remNs = 999999999
    // Exact round(999999999 * 2^64 / 10^9) = 0xFFFFFFFBB47D05F6
    {
        const TdmsNiTimestamp ts = TdmsWriter::unixUtcNsToNiTimestamp(-1LL);
        CHECK(ts.seconds == 2082844800LL - 1LL);
        CHECK(ts.fractions == 0xFFFFFFFBB47D05F6ULL);
        CHECK(TdmsWriter::niTimestampToUnixUtcNs(ts) == -1LL);
    }

    // 6. TAI -> UTC conversion (taiMinusUtcS = 37)
    {
        const qint64 taiNs = 1796050800123456789LL;
        const qint64 expectedUtcNs = taiNs - 37LL * 1000000000LL;
        const TdmsNiTimestamp ts = TdmsWriter::taiNsToNiTimestamp(taiNs, 37);
        const qint64 rtUtcNs = TdmsWriter::niTimestampToUnixUtcNs(ts);
        const qint64 errNs = std::llabs(rtUtcNs - expectedUtcNs);
        CHECK_MSG(errNs <= 1LL,
                  QStringLiteral("taiUtcRt=%1 expected=%2").arg(rtUtcNs).arg(expectedUtcNs));
    }
}

void testPathEscaping()
{
    CHECK(TdmsWriter::escapePathComponent(QStringLiteral("CH0")) == QStringLiteral("CH0"));
    CHECK(TdmsWriter::escapePathComponent(QStringLiteral("CH'0")) == QStringLiteral("CH''0"));
    CHECK(TdmsWriter::formatGroupPath(QStringLiteral("Group'A")) == QStringLiteral("/'Group''A'"));
    CHECK(TdmsWriter::formatChannelPath(QStringLiteral("Group'A"), QStringLiteral("CH'0"))
          == QStringLiteral("/'Group''A'/'CH''0'"));
    const QStringList parsed = TdmsReader::parseObjectPath(QStringLiteral("/'Group''A'/'CH''0'"));
    CHECK(parsed.size() == 2);
    if (parsed.size() == 2) {
        CHECK(parsed.at(0) == QStringLiteral("Group'A"));
        CHECK(parsed.at(1) == QStringLiteral("CH'0"));
    }
}

void testInt16MultiSegment(const QString &outDir)
{
    const QString path = QDir(outDir).filePath(QStringLiteral("test_int16_multiseg.tdms"));

    TdmsFileMeta meta;
    meta.title = QStringLiteral("WD6522 Record 12");
    meta.description = QStringLiteral("4-ch Int16 multi-segment linear-scaled waveform");
    meta.author = QStringLiteral("LAN-upper-v4");
    meta.deviceId = QStringLiteral("wd-node-01");
    meta.boardModel = QStringLiteral("WD6522");
    meta.timeSource = QStringLiteral("ptp_hw");
    meta.syncUncertaintyNs = 50000ULL;
    meta.timeScale = QStringLiteral("TAI");
    meta.taiMinusUtcS = 37;
    meta.extraProps.append(TdmsProperty::fromBool(QStringLiteral("trigger_run"), true));
    meta.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("channel_mask"), 0x0Fu));

    const qint64 startUtcNs = 1796050800123456789LL - 37LL * 1000000000LL;
    const double scales[4] = {
        0.000178070068359375,
        0.00035614013671875,
        0.000178070068359375,
        0.0000890350341796875
    };
    const double offsets[4] = {0.0, 0.0125, -0.025, 0.0};

    QVector<TdmsChannelDef> channels;
    for (int ch = 0; ch < 4; ++ch) {
        TdmsChannelDef def;
        def.name = QStringLiteral("CH%1").arg(ch);
        def.unitString = QStringLiteral("V");
        def.sampleType = TdmsSampleType::Int16;
        def.sampleRateHz = 1000000.0;
        def.startUtcEpochNs = startUtcNs;
        def.startOffsetSec = 0.0;
        def.scaleVPerLsb = scales[ch];
        def.offsetV = offsets[ch];
        def.applyNiLinearScale = true;
        def.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("channel_index"), ch));
        channels.append(def);
    }

    TdmsWriter writer;
    QString err;
    CHECK_MSG(writer.open(path, meta, QStringLiteral("Capture"), channels, &err), err);
    CHECK(writer.isOpen());

    // 4 segments: 1000, 500, 500 (tests rawDataIndex=0x00000000 MatchPrev), 2048 -> total 4048
    const quint64 segLens[4] = {1000, 500, 500, 2048};
    quint64 globalOffset = 0;
    for (int s = 0; s < 4; ++s) {
        const quint64 n = segLens[s];
        QVector<QVector<qint16>> bufs(4);
        QVector<const qint16 *> ptrs(4);
        for (int ch = 0; ch < 4; ++ch) {
            bufs[ch].resize(static_cast<int>(n));
            for (quint64 i = 0; i < n; ++i) {
                const quint64 idx = globalOffset + i;
                // Deterministic pattern covering positive and negative int16 values
                const qint32 val = static_cast<qint32>(((idx * (ch + 1) * 7 + ch * 1000) % 60000) - 30000);
                bufs[ch][static_cast<int>(i)] = static_cast<qint16>(val);
            }
            ptrs[ch] = bufs[ch].constData();
        }
        CHECK_MSG(writer.writeInt16Segment(ptrs, n, &err), err);
        globalOffset += n;
    }

    // Zero-point write is a valid no-op
    {
        QVector<const qint16 *> nullPtrs(4, nullptr);
        CHECK_MSG(writer.writeInt16Segment(nullPtrs, 0, &err), err);
    }

    CHECK(writer.totalPointsWritten() == 4048ULL);
    CHECK(writer.segmentCount() == 4ULL);
    CHECK_MSG(writer.close(&err), err);
    CHECK(!writer.isOpen());
    CHECK(QFileInfo::exists(path));

    // Read back with TdmsReader and verify bit-exact samples + metadata
    CHECK(TdmsReader::isTdmsFile(path));
    const TdmsReadResult rd = TdmsReader::readFile(path);
    CHECK_MSG(rd.valid, rd.error);
    CHECK(!rd.truncated);
    CHECK(rd.segmentCount == 4ULL);
    CHECK(rd.totalPointsAvailable == 4048ULL);
    CHECK(rd.fileMeta.title == meta.title);
    CHECK(rd.fileMeta.boardModel == QStringLiteral("WD6522"));
    CHECK(rd.fileMeta.timeSource == QStringLiteral("ptp_hw"));
    CHECK(rd.fileMeta.syncUncertaintyNs == 50000ULL);
    CHECK(rd.channels.size() == 4);
    if (rd.channels.size() == 4) {
        int sampleMismatches = 0;
        for (int ch = 0; ch < 4; ++ch) {
            const auto &c = rd.channels.at(ch);
            CHECK(c.groupName == QStringLiteral("Capture"));
            CHECK(c.name == QStringLiteral("CH%1").arg(ch));
            CHECK(c.channelIndex == ch);
            CHECK(c.isInt16());
            CHECK(c.loadedPointCount() == 4048);
            CHECK(c.hasLinearScale);
            CHECK(std::fabs(c.sampleRateHz - 1000000.0) < 1e-3);
            CHECK(std::fabs(c.scaleVPerLsb - scales[ch]) < 1e-12);
            CHECK(std::fabs(c.offsetV - offsets[ch]) < 1e-12);
            CHECK(std::llabs(c.startUtcEpochNs - startUtcNs) <= 1LL);
            for (int i = 0; i < 4048; ++i) {
                const qint16 expected = static_cast<qint16>(((quint64(i) * (ch + 1) * 7 + ch * 1000) % 60000) - 30000);
                if (c.rawInt16.at(i) != expected) ++sampleMismatches;
            }
            const double phys0 = c.sampleAtPhysical(0);
            const double exp0 = double(c.rawInt16.at(0)) * scales[ch] + offsets[ch];
            CHECK(std::fabs(phys0 - exp0) < 1e-12);
        }
        CHECK(sampleMismatches == 0);
    }

    // Truncated read cap verification
    const TdmsReadResult cap = TdmsReader::readFile(path, 1234ULL);
    CHECK_MSG(cap.valid, cap.error);
    CHECK(cap.truncated);
    CHECK(cap.totalPointsAvailable == 4048ULL);
    CHECK(cap.channels.size() == 4 && cap.channels.first().loadedPointCount() == 1234);
}

void testFloat64Utf8AndSpecialPaths(const QString &outDir)
{
    const QString path = QDir(outDir).filePath(QStringLiteral("test_float64_utf8.tdms"));

    TdmsFileMeta meta;
    meta.title = QStringLiteral("波形导出测试_UTF8");
    meta.description = QStringLiteral("含单引号'与中文备注的 Float64 物理电压导出");
    meta.author = QStringLiteral("便携采数仪");
    meta.deviceId = QStringLiteral("wd-node-7104");
    meta.boardModel = QStringLiteral("WD7104");
    meta.timeSource = QStringLiteral("pc_sync");
    meta.syncUncertaintyNs = 2000000ULL;
    meta.timeScale = QStringLiteral("UTC");
    meta.taiMinusUtcS = 37;
    meta.extraProps.append(TdmsProperty::fromInt64(QStringLiteral("custom_i64"), -9876543210123LL));
    meta.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("custom_dbl"), 3.141592653589793));
    meta.extraProps.append(TdmsProperty::fromTimestamp(
        QStringLiteral("custom_ts"),
        TdmsWriter::unixUtcNsToNiTimestamp(1796050800123456789LL)));

    QVector<TdmsChannelDef> channels;
    const QString chNames[2] = {QStringLiteral("CH'0"), QStringLiteral("CH'1_电压")};
    for (int ch = 0; ch < 2; ++ch) {
        TdmsChannelDef def;
        def.name = chNames[ch];
        def.unitString = QStringLiteral("V");
        def.sampleType = TdmsSampleType::Float64;
        def.sampleRateHz = 125000000.0; // 125 MS/s (WD7104)
        def.startUtcEpochNs = 1796050800123456789LL;
        def.startOffsetSec = -0.0000125;
        def.applyNiLinearScale = false;
        channels.append(def);
    }

    TdmsWriter writer;
    QString err;
    CHECK_MSG(writer.open(path, meta, QStringLiteral("Group'测试"), channels, &err), err);

    const quint64 segLens[2] = {128, 256};
    quint64 globalOffset = 0;
    for (int s = 0; s < 2; ++s) {
        const quint64 n = segLens[s];
        QVector<QVector<double>> bufs(2);
        QVector<const double *> ptrs(2);
        for (int ch = 0; ch < 2; ++ch) {
            bufs[ch].resize(static_cast<int>(n));
            for (quint64 i = 0; i < n; ++i) {
                const quint64 idx = globalOffset + i;
                bufs[ch][static_cast<int>(i)] =
                    (ch == 0 ? 1.0 : -1.0) * (static_cast<double>(idx) * 0.0125 + 0.5 * ch);
            }
            ptrs[ch] = bufs[ch].constData();
        }
        CHECK_MSG(writer.writeDoubleSegment(ptrs, n, &err), err);
        globalOffset += n;
    }

    CHECK(writer.totalPointsWritten() == 384ULL);
    CHECK(writer.segmentCount() == 2ULL);
    CHECK_MSG(writer.close(&err), err);
    CHECK(QFileInfo::exists(path));

    const TdmsReadResult rd = TdmsReader::readFile(path);
    CHECK_MSG(rd.valid, rd.error);
    CHECK(rd.fileMeta.title == meta.title);
    CHECK(rd.fileMeta.description == meta.description);
    CHECK(rd.fileMeta.author == meta.author);
    CHECK(rd.fileMeta.boardModel == QStringLiteral("WD7104"));
    CHECK(rd.channels.size() == 2);
    if (rd.channels.size() == 2) {
        CHECK(rd.channels.at(0).groupName == QStringLiteral("Group'测试"));
        CHECK(rd.channels.at(0).name == QStringLiteral("CH'0"));
        CHECK(rd.channels.at(1).name == QStringLiteral("CH'1_电压"));
        CHECK(std::fabs(rd.channels.at(0).sampleRateHz - 125000000.0) < 1.0);
        CHECK(std::fabs(rd.channels.at(0).startOffsetSec - (-0.0000125)) < 1e-12);
        int mismatches = 0;
        for (int ch = 0; ch < 2; ++ch) {
            CHECK(!rd.channels.at(ch).isInt16());
            CHECK(rd.channels.at(ch).loadedPointCount() == 384);
            for (int i = 0; i < 384; ++i) {
                const double expV = (ch == 0 ? 1.0 : -1.0) * (double(i) * 0.0125 + 0.5 * ch);
                if (std::fabs(rd.channels.at(ch).physValues.at(i) - expV) > 1e-12) ++mismatches;
            }
        }
        CHECK(mismatches == 0);
    }
}

void testTriggerInterleavedAndPowerLossRecovery(const QString &outDir)
{
    // 1. Trigger & protocol error properties round-trip
    {
        const QString path = QDir(outDir).filePath(QStringLiteral("test_trigger_props.tdms"));
        TdmsFileMeta meta;
        meta.title = QStringLiteral("ErrorCapture");
        meta.extraProps.append(TdmsProperty::fromInt64(QStringLiteral("trigger_point"), 250));
        meta.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("trigger_channel"), 1));
        meta.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("trigger_edge"), 1));
        meta.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("trigger_level_v"), 1.65));
        meta.extraProps.append(TdmsProperty::fromBool(QStringLiteral("trigger_channel_mode"), true));
        meta.extraProps.append(TdmsProperty::fromString(QStringLiteral("bus_kind"), QStringLiteral("can")));
        meta.extraProps.append(TdmsProperty::fromString(QStringLiteral("error_type"), QStringLiteral("CRC校验错误")));
        meta.extraProps.append(TdmsProperty::fromString(QStringLiteral("error_summary"), QStringLiteral("ID=0x123")));

        TdmsChannelDef c0;
        c0.name = QStringLiteral("CH1");
        c0.sampleType = TdmsSampleType::Int16;
        c0.sampleRateHz = 2000000.0;
        c0.startOffsetSec = -250.0 / 2000000.0;
        c0.scaleVPerLsb = 0.0005;
        c0.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("channel_index"), 1));
        c0.extraProps.append(TdmsProperty::fromString(QStringLiteral("channel_alias"), QStringLiteral("CAN_H")));

        QVector<qint16> data(1000, 1234);
        TdmsWriter w;
        QString err;
        CHECK_MSG(w.open(path, meta, QStringLiteral("Waveforms"), {c0}, &err), err);
        CHECK_MSG(w.writeInt16Segment({data.constData()}, 1000ULL, &err), err);
        CHECK_MSG(w.close(&err), err);

        const TdmsReadResult rd = TdmsReader::readFile(path);
        CHECK_MSG(rd.valid, rd.error);
        CHECK(rd.hasTrigger && rd.triggerPoint == 250);
        CHECK(rd.triggerChannel == 1 && rd.triggerEdge == 1 && rd.triggerChannelMode);
        CHECK(std::fabs(rd.triggerLevelV - 1.65) < 1e-9);
        CHECK(rd.errorBusKind == QStringLiteral("can"));
        CHECK(rd.errorType == QStringLiteral("CRC校验错误"));
        CHECK(rd.channels.size() == 1 && rd.channels.first().alias == QStringLiteral("CAN_H"));
        CHECK(rd.channels.first().channelIndex == 1);

        // Simulate abrupt power loss: overwrite nextSegmentOffset of segment 0 with 0xFFFFFFFFFFFFFFFF and append junk tail
        QByteArray rawFile;
        {
            QFile f(path);
            CHECK(f.open(QIODevice::ReadOnly));
            rawFile = f.readAll();
        }
        const quint64 unlim = qToLittleEndian<quint64>(0xFFFFFFFFFFFFFFFFULL);
        std::memcpy(rawFile.data() + 12, &unlim, 8);
        const QString powerLossPath = QDir(outDir).filePath(QStringLiteral("test_powerloss.tdms"));
        {
            QFile f(powerLossPath);
            CHECK(f.open(QIODevice::WriteOnly));
            f.write(rawFile);
            f.write("TRUNC", 5);
        }
        const TdmsReadResult rec = TdmsReader::readFile(powerLossPath);
        CHECK_MSG(rec.valid, rec.error);
        CHECK(rec.channels.size() == 1 && rec.channels.first().loadedPointCount() == 1000);
        CHECK(rec.channels.first().rawInt16.at(999) == 1234);
    }

    // 2. Interleaved TDMS segment (kTocInterleavedData) decoding verification
    {
        const QString path = QDir(outDir).filePath(QStringLiteral("test_interleaved.tdms"));
        auto putU32 = [](QByteArray &b, quint32 v) {
            const quint32 le = qToLittleEndian(v);
            b.append(reinterpret_cast<const char *>(&le), 4);
        };
        auto putU64 = [](QByteArray &b, quint64 v) {
            const quint64 le = qToLittleEndian(v);
            b.append(reinterpret_cast<const char *>(&le), 8);
        };
        auto putStr = [&](QByteArray &b, const char *s) {
            const QByteArray u(s);
            putU32(b, quint32(u.size()));
            b.append(u);
        };

        QByteArray meta;
        putU32(meta, 4u);
        putStr(meta, "/"); putU32(meta, 0xFFFFFFFFu); putU32(meta, 0u);
        putStr(meta, "/'G'"); putU32(meta, 0xFFFFFFFFu); putU32(meta, 0u);
        putStr(meta, "/'G'/'CH0'"); putU32(meta, 20u); putU32(meta, 0x02u); putU32(meta, 1u); putU64(meta, 4ULL); putU32(meta, 0u);
        putStr(meta, "/'G'/'CH1'"); putU32(meta, 20u); putU32(meta, 0x02u); putU32(meta, 1u); putU64(meta, 4ULL); putU32(meta, 0u);

        QByteArray raw;
        const qint16 interleaved[8] = {10, 100, 20, 200, 30, 300, 40, 400};
        for (int i = 0; i < 8; ++i) {
            const qint16 le = qToLittleEndian(interleaved[i]);
            raw.append(reinterpret_cast<const char *>(&le), 2);
        }

        QByteArray lead;
        lead.append("TDSm", 4);
        const quint32 toc = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5); // Meta + NewObj + Raw + Interleaved
        putU32(lead, toc);
        putU32(lead, 4713u);
        putU64(lead, quint64(meta.size() + raw.size()));
        putU64(lead, quint64(meta.size()));

        QFile f(path);
        CHECK(f.open(QIODevice::WriteOnly));
        f.write(lead);
        f.write(meta);
        f.write(raw);
        f.close();

        const TdmsReadResult rd = TdmsReader::readFile(path);
        CHECK_MSG(rd.valid, rd.error);
        CHECK(rd.channels.size() == 2);
        if (rd.channels.size() == 2) {
            CHECK(rd.channels.at(0).rawInt16 == QVector<qint16>({10, 20, 30, 40}));
            CHECK(rd.channels.at(1).rawInt16 == QVector<qint16>({100, 200, 300, 400}));
        }
    }
}

void testEmptyCloseAndErrorHandling(const QString &outDir)
{
    // Empty file (0 data segments) must still close cleanly into a valid TDMS file
    {
        const QString path = QDir(outDir).filePath(QStringLiteral("test_empty.tdms"));
        TdmsFileMeta meta;
        meta.title = QStringLiteral("EmptyCapture");
        TdmsChannelDef ch;
        ch.name = QStringLiteral("CH0");
        ch.sampleType = TdmsSampleType::Int16;
        ch.sampleRateHz = 1000.0;
        ch.startUtcEpochNs = 1796050800000000000LL;

        TdmsWriter writer;
        QString err;
        CHECK_MSG(writer.open(path, meta, QStringLiteral("G0"), {ch}, &err), err);
        CHECK_MSG(writer.close(&err), err);
        CHECK(QFileInfo::exists(path));
        CHECK(QFileInfo(path).size() > 28);
    }

    // Validation failures
    {
        TdmsWriter writer;
        QString err;
        TdmsFileMeta meta;
        TdmsChannelDef ch0;
        ch0.name = QStringLiteral("CH0");
        ch0.sampleRateHz = 1000.0;

        // Duplicate channel name
        CHECK(!writer.open(QDir(outDir).filePath(QStringLiteral("bad1.tdms")),
                           meta,
                           QStringLiteral("G"),
                           {ch0, ch0},
                           &err));
        CHECK(!err.isEmpty());

        // Invalid sample rate
        TdmsChannelDef badRate = ch0;
        badRate.sampleRateHz = 0.0;
        CHECK(!writer.open(QDir(outDir).filePath(QStringLiteral("bad2.tdms")),
                           meta,
                           QStringLiteral("G"),
                           {badRate},
                           &err));

        // Wrong write method (Double on Int16 channel)
        CHECK(writer.open(QDir(outDir).filePath(QStringLiteral("bad3.tdms")),
                          meta,
                          QStringLiteral("G"),
                          {ch0},
                          &err));
        const double dummy = 1.0;
        CHECK(!writer.writeDoubleSegment({&dummy}, 1, &err));
        // Wrong channel count
        const qint16 s = 42;
        CHECK(!writer.writeInt16Segment({&s, &s}, 1, &err));
        // Null pointer for non-zero points
        CHECK(!writer.writeInt16Segment({nullptr}, 1, &err));
        writer.cancel();
        CHECK(!writer.isOpen());
        CHECK(!QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("bad3.tdms"))));
    }
}

void testThroughput8MB(const QString &outDir)
{
    const QString path = QDir(outDir).filePath(QStringLiteral("test_throughput_8mb.tdms"));
    const quint64 chunkPts = 125000ULL;
    const int numChunks = 8; // 8 * 125,000 = 1,000,000 pts/ch * 4 ch * 2 B = 8 MB raw

    TdmsFileMeta meta;
    meta.title = QStringLiteral("Throughput8MB");
    meta.boardModel = QStringLiteral("WD6522");

    QVector<TdmsChannelDef> channels;
    for (int ch = 0; ch < 4; ++ch) {
        TdmsChannelDef def;
        def.name = QStringLiteral("CH%1").arg(ch);
        def.sampleType = TdmsSampleType::Int16;
        def.sampleRateHz = 1000000.0;
        def.startUtcEpochNs = 1796050800000000000LL;
        def.scaleVPerLsb = 0.000178070068359375;
        channels.append(def);
    }

    QVector<QVector<qint16>> bufs(4);
    QVector<const qint16 *> ptrs(4);
    for (int ch = 0; ch < 4; ++ch) {
        bufs[ch].resize(static_cast<int>(chunkPts));
        for (quint64 i = 0; i < chunkPts; ++i) {
            bufs[ch][static_cast<int>(i)] = static_cast<qint16>((i + ch * 17) & 0x7FFF);
        }
        ptrs[ch] = bufs[ch].constData();
    }

    QElapsedTimer timer;
    timer.start();

    TdmsWriter writer;
    QString err;
    CHECK_MSG(writer.open(path, meta, QStringLiteral("Perf"), channels, &err), err);
    for (int c = 0; c < numChunks; ++c) {
        CHECK_MSG(writer.writeInt16Segment(ptrs, chunkPts, &err), err);
    }
    CHECK_MSG(writer.close(&err), err);

    const qint64 elapsedMs = timer.elapsed();
    const qint64 fileSize = QFileInfo(path).size();
    CHECK(writer.totalPointsWritten() == 1000000ULL);
    CHECK(fileSize > 8000000LL);
    CHECK(elapsedMs < 10000LL); // Must easily finish well under 10s (typically < 100ms)

    const double mbPerSec =
        (elapsedMs > 0) ? (static_cast<double>(fileSize) / (1024.0 * 1024.0)) / (elapsedMs / 1000.0)
                        : 9999.0;
    std::printf("[PERF] Wrote 4ch x 1M Int16 (%lld bytes) in %lld ms (%.1f MB/s)\n",
                static_cast<long long>(fileSize),
                static_cast<long long>(elapsedMs),
                mbPerSec);

    QElapsedTimer readTimer;
    readTimer.start();
    const TdmsReadResult rd = TdmsReader::readFile(path);
    const qint64 readMs = readTimer.elapsed();
    CHECK_MSG(rd.valid, rd.error);
    CHECK(rd.channels.size() == 4);
    CHECK(rd.totalPointsAvailable == 1000000ULL);
    if (rd.channels.size() == 4) {
        CHECK(rd.channels.at(0).rawInt16.size() == 1000000);
        CHECK(rd.channels.at(3).rawInt16.at(999999) == static_cast<qint16>((124999 + 3 * 17) & 0x7FFF));
    }
    CHECK(readMs < 10000LL);
    const double readMbPerSec =
        (readMs > 0) ? (static_cast<double>(fileSize) / (1024.0 * 1024.0)) / (readMs / 1000.0)
                     : 9999.0;
    std::printf("[PERF] Read  4ch x 1M Int16 (%lld bytes) in %lld ms (%.1f MB/s)\n",
                static_cast<long long>(fileSize),
                static_cast<long long>(readMs),
                readMbPerSec);
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    QString outDir = QDir::currentPath();
    if (argc >= 2) {
        outDir = QString::fromLocal8Bit(argv[1]);
    }
    QDir().mkpath(outDir);

    testNiTimestampConversions();
    testPathEscaping();
    testInt16MultiSegment(outDir);
    testFloat64Utf8AndSpecialPaths(outDir);
    testTriggerInterleavedAndPowerLossRecovery(outDir);
    testEmptyCloseAndErrorHandling(outDir);
    testThroughput8MB(outDir);

    std::printf("[SUMMARY] passed=%d failed=%d\n", g_passCount, g_failCount);
    return (g_failCount == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
