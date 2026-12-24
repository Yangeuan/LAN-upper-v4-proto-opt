#include "MainWindow.h"

#include "dataparser.h"
#include "datasource.h"
#include "parameterpanel.h"
#include "plotarea.h"
#include "protocol.h"
#include "protocol_decode_controller.h"
#include "protocol_panel.h"
#include "record_replay_dialog.h"
#include "scope_dsp.h"
#include "scope_icons.h"
#include "scope_thread_pools.h"
#include "si_unit_input.h"
#include "smb_record_reader.h"
#include "http_range_record_client.h"
#include "eye_diagram_dock.h"
#include "tdms_reader.h"
#include "tdms_writer.h"
#include "test_report_exporter.h"
#include "toast_notification.h"
#include "voltageconverter.h"
#include "waveformwidget.h"
#include "workspace_preset_io.h"

#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDockWidget>
#include <QEventLoop>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QProgressDialog>
#include <QUrl>
#include <QSaveFile>
#include <QSettings>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTextStream>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QtConcurrentRun>
#include <QtMath>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

namespace {
double pickNiceVoltPerDiv(double maxAbs)
{
    if (!std::isfinite(maxAbs) || maxAbs <= 0.0) return 1.0;
    const double rawDiv = maxAbs / 3.0;
    const double decade = std::pow(10.0, std::floor(std::log10(rawDiv)));
    for (double m : {1.0, 2.0, 5.0, 10.0}) {
        const double cand = m * decade;
        if (cand >= rawDiv * (1.0 - 1e-6))
            return qBound(0.001, cand, 10000.0);
    }
    return qBound(0.001, 10.0 * decade, 10000.0);
}
} // namespace

void MainWindow::save()
{
    exportTdms();
}

namespace {
struct ExportChannelSnap {
    int ch = 0;
    QString headerName;
    QString tdmsName;
    QString alias;
    QString unit = QStringLiteral("V");
    QVector<qint16> raw;        // O(1) 隐式共享（来自 cd.samples）或环形缓冲快照
    QVector<double> processed;  // 仅 Average/Envelope/HiRes 等存在 processedSamples 时使用
    ChannelConditionParams cparams;
    AcqProcessMode procMode = AcqProcessMode::Sample;
    double sampleRate = 0.0;
    double displayVoltPerDiv = 0.0;
    double displayOffsetV = 0.0;
    bool hasGlobalMean = false;
    double globalMeanCode = 0.0;

    int totalPoints() const
    {
        return !processed.isEmpty() ? processed.size() : raw.size();
    }

    bool canExportInt16Tdms() const
    {
        if (!processed.isEmpty()) return false;
        if (procMode != AcqProcessMode::Sample && procMode != AcqProcessMode::PeakDetect) return false;
        if (cparams.coupling == CouplingMode::GND) return false;
        if (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied) return false;
        if (cparams.bwLimitHz > 0) return false;
        return !raw.isEmpty();
    }
};

QVector<ExportChannelSnap> snapshotChannelsForExport(const WaveformModel *model,
                                                     const QList<int> &chs,
                                                     double &outSampleRate,
                                                     double &outT0Point,
                                                     int &outCommonPoints)
{
    QVector<ExportChannelSnap> snaps;
    snaps.reserve(chs.size());
    outSampleRate = 0.0;
    outCommonPoints = std::numeric_limits<int>::max();
    const auto &completed = model->completedCapture();
    outT0Point = completed.received ? completed.triggerPointExact : 0.0;
    if (completed.received && completed.sampleRate > 0)
        outSampleRate = double(completed.sampleRate);

    for (int ch : chs) {
        if (ch < 0 || ch >= model->numChannels()) continue;
        const auto &cd = model->channel(ch);
        ExportChannelSnap snap;
        snap.ch = ch;
        snap.headerName = QStringLiteral("%1(%2)").arg(cd.displayName(ch), cd.unit);
        snap.tdmsName = QStringLiteral("CH%1").arg(ch);
        snap.alias = cd.alias.trimmed();
        snap.unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
        snap.procMode = model->acqProcessMode();
        snap.displayVoltPerDiv = cd.displayVoltPerDiv;
        snap.displayOffsetV = cd.displayOffsetV;

        if (completed.received && (completed.mask & (1u << ch))) {
            snap.sampleRate = completed.sampleRate > 0 ? double(completed.sampleRate) : cd.sampleRate;
            if (!cd.processedSamples.isEmpty()) {
                snap.processed = cd.processedSamples;
            } else if (!cd.samples.isEmpty()) {
                const int avail = qMin(completed.points, cd.samples.size());
                snap.raw = (avail == cd.samples.size()) ? cd.samples : cd.samples.mid(0, avail);
                snap.cparams = cd.conditionParams((completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
                snap.cparams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
                snap.cparams.cardRange = completed.cardRange;
                snap.hasGlobalMean = completed.hasMeanCode[ch];
                snap.globalMeanCode = completed.meanCode[ch];
            }
        } else {
            snap.sampleRate = cd.sampleRate;
            snap.cparams = cd.conditionParams(cd.hwAcCoupled);
            if (!cd.offlineData && cd.ring && cd.ring->available() > 0) {
                quint32 count = cd.ring->available();
                if (cd.ring->indexed()) {
                    const quint64 end = cd.ring->endPoint();
                    const auto spans = cd.ring->pointSpans(end > count ? end - count : 0, end);
                    if (!spans.isEmpty()) count = quint32(spans.last().end - spans.last().first);
                }
                snap.raw.resize(int(count));
                snap.raw.resize(int(cd.ring->readWindowBack(snap.raw.data(), count)));
            } else if (!cd.samples.isEmpty()) {
                snap.raw = cd.samples; // O(1) 隐式共享，零拷贝，保留完整长度（不截断尾部 1M！）
            }
        }
        const int n = snap.totalPoints();
        if (n <= 0) continue;
        if (snap.sampleRate > 0.0 && outSampleRate <= 0.0) outSampleRate = snap.sampleRate;
        outCommonPoints = qMin(outCommonPoints, n);
        snaps.append(std::move(snap));
    }
    if (snaps.isEmpty()) outCommonPoints = 0;
    return snaps;
}

inline void csvAppendUInt64(char *&p, quint64 v)
{
    static constexpr char kDig2[201] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    char tmp[24];
    char *e = tmp + 24;
    while (v >= 100ULL) {
        const unsigned idx = unsigned((v % 100ULL) * 2ULL);
        v /= 100ULL;
        e -= 2;
        e[0] = kDig2[idx];
        e[1] = kDig2[idx + 1];
    }
    if (v >= 10ULL) {
        const unsigned idx = unsigned(v * 2ULL);
        e -= 2;
        e[0] = kDig2[idx];
        e[1] = kDig2[idx + 1];
    } else {
        *--e = char('0' + v);
    }
    const size_t len = size_t(tmp + 24 - e);
    std::memcpy(p, e, len);
    p += len;
}

inline void csvAppendFixed6(char *&p, double val)
{
    static constexpr char kDig2[201] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    if (!std::isfinite(val) || std::abs(val) >= 1e11) {
        const int n = std::snprintf(p, 32, "%.6f", val);
        if (n > 0) p += n;
        return;
    }
    const qint64 scaled = llround(val * 1000000.0);
    quint64 absS = 0;
    if (scaled < 0) {
        *p++ = '-';
        absS = quint64(-scaled);
    } else {
        absS = quint64(scaled);
    }
    csvAppendUInt64(p, absS / 1000000ULL);
    *p++ = '.';
    const unsigned frac = unsigned(absS % 1000000ULL);
    const unsigned p0 = (frac / 10000u) * 2u;
    const unsigned p1 = ((frac / 100u) % 100u) * 2u;
    const unsigned p2 = (frac % 100u) * 2u;
    p[0] = kDig2[p0]; p[1] = kDig2[p0 + 1];
    p[2] = kDig2[p1]; p[3] = kDig2[p1 + 1];
    p[4] = kDig2[p2]; p[5] = kDig2[p2 + 1];
    p += 6;
}

inline void csvAppendDoubleG7(char *&p, double val)
{
    if (!std::isfinite(val)) {
        const int n = std::snprintf(p, 32, "%.7g", val);
        if (n > 0) p += n;
        return;
    }
    const double av = std::abs(val);
    if (av == 0.0) {
        *p++ = '0';
        return;
    }
    if (av >= 1e-4 && av < 1e7) {
        static constexpr double kPow10[11] = {
            1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10
        };
        int e10 = 0;
        if (av >= 1.0) {
            if (av >= 1e3) e10 = (av >= 1e5) ? (av >= 1e6 ? 6 : 5) : (av >= 1e4 ? 4 : 3);
            else           e10 = (av >= 1e2) ? 2 : (av >= 1e1 ? 1 : 0);
        } else {
            e10 = (av >= 1e-2) ? (av >= 1e-1 ? -1 : -2) : (av >= 1e-3 ? -3 : -4);
        }
        int fracDigits = 6 - e10;
        quint64 rounded = quint64(llround(av * kPow10[fracDigits]));
        if (rounded >= 10000000ULL) {
            rounded /= 10ULL;
            --fracDigits;
            ++e10;
        }
        if (rounded == 0ULL) {
            *p++ = '0';
            return;
        }
        if (e10 >= 7) {
            const int n = std::snprintf(p, 32, "%.7g", val);
            if (n > 0) p += n;
            return;
        }
        if (val < 0.0) *p++ = '-';
        while (fracDigits > 0 && (rounded % 10ULL) == 0ULL) {
            rounded /= 10ULL;
            --fracDigits;
        }
        if (fracDigits <= 0) {
            csvAppendUInt64(p, rounded);
            return;
        }
        static constexpr quint64 kPow10U[11] = {
            1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL,
            1000000ULL, 10000000ULL, 100000000ULL, 1000000000ULL, 10000000000ULL
        };
        const quint64 div = kPow10U[fracDigits];
        csvAppendUInt64(p, rounded / div);
        *p++ = '.';
        quint64 fr = rounded % div;
        for (int d = fracDigits - 1; d >= 0; --d) {
            p[d] = char('0' + (fr % 10ULL));
            fr /= 10ULL;
        }
        p += fracDigits;
        return;
    }
    const int n = std::snprintf(p, 32, "%.7g", val);
    if (n > 0) p += n;
}

QString writeCsvSnapsStreamed(const QString &filePath,
                              const QVector<ExportChannelSnap> &snaps,
                              int lo, int hi,
                              double sampleRate, double t0Point,
                              const std::atomic_bool *cancel,
                              const std::function<void(int)> &onPercent)
{
    if (snaps.isEmpty() || hi <= lo || sampleRate <= 0.0)
        return QStringLiteral("无样点数据可导出");

    const int numCh = snaps.size();
    QVector<double> meanCodes(numCh, 0.0);
    QVector<bool> needFullCond(numCh, false);
    QVector<double> scales(numCh, 1.0);
    QVector<double> offsets(numCh, 0.0);
    QVector<bool> isGnd(numCh, false);
    for (int i = 0; i < numCh; ++i) {
        const auto &s = snaps.at(i);
        scales[i] = ScopeDsp::effectiveScale(s.cparams);
        offsets[i] = s.cparams.offsetV;
        isGnd[i] = (s.cparams.coupling == CouplingMode::GND);
        if (!s.processed.isEmpty()) continue;
        const bool softAc = (!isGnd[i] && s.cparams.coupling == CouplingMode::AC && !s.cparams.hardwareAcApplied);
        const bool hasFilter = (s.cparams.bwLimitHz > 0 && s.cparams.sampleRate > 0.0) ||
                               (s.procMode == AcqProcessMode::HiRes);
        if (hasFilter) {
            needFullCond[i] = true;
        } else if (softAc) {
            if (s.hasGlobalMean) {
                meanCodes[i] = s.globalMeanCode;
            } else if (!s.raw.isEmpty()) {
                qint64 sum = 0;
                const qint16 *ptr = s.raw.constData();
                for (int k = 0; k < s.raw.size(); ++k) sum += ptr[k];
                meanCodes[i] = double(sum) / double(s.raw.size());
            }
            offsets[i] = -meanCodes[i] * scales[i];
        }
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly))
        return file.errorString();

    QByteArray header;
    header.reserve(512);
    header.append(QStringLiteral("# 加固型分布式存储示波器 CSV 导出\n").toUtf8());
    header.append(QStringLiteral("# 采样率_Hz: %1\n").arg(sampleRate, 0, 'f', 3).toUtf8());
    header.append(QStringLiteral("# 总点数: %1\n").arg(hi - lo).toUtf8());
    header.append("Time_ms");
    for (const auto &s : snaps) {
        header.append(',');
        header.append(s.headerName.toUtf8());
    }
    header.append('\n');
    if (file.write(header) != header.size()) {
        file.cancelWriting();
        return file.errorString();
    }

    const double dtMs = 1000.0 / sampleRate;
    constexpr int kChunkPts = 65536;
    const int totalPts = hi - lo;
    int lastPct = -1;

    constexpr size_t kOutBufSize = 2 * 1024 * 1024;
    const size_t kFlushWatermark = kOutBufSize - size_t(numCh * 32 + 128);
    std::vector<char> outBuf(kOutBufSize);
    char *bufStart = outBuf.data();
    char *p = bufStart;

    auto flushBuf = [&]() -> bool {
        if (p == bufStart) return true;
        const qint64 len = qint64(p - bufStart);
        p = bufStart;
        return file.write(bufStart, len) == len;
    };

    QVector<QVector<double>> chunkPhys(numCh);
    QVector<const double *> procPtrs(numCh, nullptr);
    QVector<const qint16 *> rawPtrs(numCh, nullptr);
    for (int i = 0; i < numCh; ++i) {
        if (!snaps.at(i).processed.isEmpty()) procPtrs[i] = snaps.at(i).processed.constData();
        else if (!snaps.at(i).raw.isEmpty()) rawPtrs[i] = snaps.at(i).raw.constData();
    }

    for (int chunkStart = lo; chunkStart < hi; chunkStart += kChunkPts) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            file.cancelWriting();
            return QStringLiteral("已取消");
        }
        const int chunkEnd = qMin(hi, chunkStart + kChunkPts);
        const int cnt = chunkEnd - chunkStart;

        for (int i = 0; i < numCh; ++i) {
            const auto &s = snaps.at(i);
            if (!s.processed.isEmpty() || !needFullCond[i]) continue;
            int settle = 0;
            if (s.cparams.bwLimitHz > 0 && s.cparams.sampleRate > 0.0)
                settle = qBound(64, int(std::ceil(3.0 * s.cparams.sampleRate / double(s.cparams.bwLimitHz))), 16384);
            else if (s.procMode == AcqProcessMode::HiRes)
                settle = 32;
            const int sliceLo = qMax(0, chunkStart - settle);
            const int sliceHi = qMin(s.raw.size(), chunkEnd + 16);
            QVector<double> tmp = ScopeDsp::conditionSamples(
                s.raw.constData() + sliceLo, sliceHi - sliceLo, s.cparams);
            if (s.procMode == AcqProcessMode::HiRes)
                tmp = ScopeDsp::applyHiRes(tmp, qBound(4, s.raw.size() / 400, 16));
            chunkPhys[i] = tmp.mid(chunkStart - sliceLo, cnt);
        }

        const double *scPtr = scales.constData();
        const double *offPtr = offsets.constData();
        const bool *gndPtr = isGnd.constData();
        const bool *condPtr = needFullCond.constData();

        for (int k = 0; k < cnt; ++k) {
            if (size_t(p - bufStart) >= kFlushWatermark) {
                if (!flushBuf()) {
                    file.cancelWriting();
                    return file.errorString();
                }
            }
            const int idx = chunkStart + k;
            const double tMs = (double(idx) - t0Point) * dtMs;
            csvAppendFixed6(p, tMs);
            for (int i = 0; i < numCh; ++i) {
                *p++ = ',';
                double val = 0.0;
                if (procPtrs[i]) {
                    val = procPtrs[i][idx];
                } else if (condPtr[i]) {
                    val = chunkPhys.at(i).constData()[k];
                } else if (!gndPtr[i] && rawPtrs[i]) {
                    val = double(rawPtrs[i][idx]) * scPtr[i] + offPtr[i];
                }
                csvAppendDoubleG7(p, val);
            }
            *p++ = '\n';
        }
        if (onPercent && totalPts > 0) {
            const int pct = qBound(0, int((qint64(chunkEnd - lo) * 100LL) / totalPts), 100);
            if (pct != lastPct) {
                lastPct = pct;
                onPercent(pct);
            }
        }
    }
    if (!flushBuf() || !file.commit())
        return file.errorString();
    return {};
}
QVector<TdmsProperty> buildProtocolTdmsRootProps(const ProtocolDecodeController *pc, bool dockOpen)
{
    QVector<TdmsProperty> props;
    if (!pc || !dockOpen || !pc->isActiveBusEnabled()) return props;

    QString busKey;
    QJsonObject cfgObj;
    switch (pc->activeBus()) {
    case ProtocolBusKind::Serial:
        busKey = QStringLiteral("serial");
        cfgObj = WorkspacePresetIo::serialConfigToJson(pc->config(), true);
        cfgObj.insert(QStringLiteral("decodeModbusRtu"), pc->config().decodeModbusRtu);
        break;
    case ProtocolBusKind::Spi:
        busKey = QStringLiteral("spi");
        cfgObj = WorkspacePresetIo::spiConfigToJson(pc->spiConfig());
        break;
    case ProtocolBusKind::I2c: {
        busKey = QStringLiteral("i2c");
        const auto &c = pc->i2cConfig();
        cfgObj.insert(QStringLiteral("sclCh"), c.sclCh);
        cfgObj.insert(QStringLiteral("sdaCh"), c.sdaCh);
        cfgObj.insert(QStringLiteral("sclThreshV"), c.sclThreshV);
        cfgObj.insert(QStringLiteral("sdaThreshV"), c.sdaThreshV);
        cfgObj.insert(QStringLiteral("hysteresisV"), c.hysteresisV);
        cfgObj.insert(QStringLiteral("includeRwInAddress"), c.includeRwInAddress);
        cfgObj.insert(QStringLiteral("radix"), int(c.radix));
        break;
    }
    case ProtocolBusKind::Can: {
        busKey = QStringLiteral("can");
        const auto &c = pc->canConfig();
        cfgObj.insert(QStringLiteral("differential"), c.differential);
        cfgObj.insert(QStringLiteral("chA"), c.chA);
        cfgObj.insert(QStringLiteral("chB"), c.chB);
        cfgObj.insert(QStringLiteral("bitrate"), c.bitrate);
        cfgObj.insert(QStringLiteral("samplePointPct"), c.samplePointPct);
        cfgObj.insert(QStringLiteral("thresholdV"), c.thresholdV);
        cfgObj.insert(QStringLiteral("hysteresisV"), c.hysteresisV);
        cfgObj.insert(QStringLiteral("invertLogic"), c.invertLogic);
        cfgObj.insert(QStringLiteral("enableDbc"), c.enableDbc);
        if (!c.dbcFilePath.trimmed().isEmpty())
            cfgObj.insert(QStringLiteral("dbcFileName"), QFileInfo(c.dbcFilePath).fileName());
        cfgObj.insert(QStringLiteral("radix"), int(c.radix));
        break;
    }
    case ProtocolBusKind::Arinc429: {
        busKey = QStringLiteral("arinc429");
        const auto &c = pc->arinc429Config();
        cfgObj.insert(QStringLiteral("differential"), c.differential);
        cfgObj.insert(QStringLiteral("chA"), c.chA);
        cfgObj.insert(QStringLiteral("chB"), c.chB);
        cfgObj.insert(QStringLiteral("bitrate"), c.bitrate);
        cfgObj.insert(QStringLiteral("highThreshV"), c.highThreshV);
        cfgObj.insert(QStringLiteral("lowThreshV"), c.lowThreshV);
        cfgObj.insert(QStringLiteral("hysteresisV"), c.hysteresisV);
        cfgObj.insert(QStringLiteral("oddParity"), c.oddParity);
        cfgObj.insert(QStringLiteral("decodeEngineeringUnits"), c.decodeEngineeringUnits);
        cfgObj.insert(QStringLiteral("radix"), int(c.radix));
        break;
    }
    case ProtocolBusKind::Mil1553: {
        busKey = QStringLiteral("mil1553");
        const auto &c = pc->mil1553Config();
        cfgObj.insert(QStringLiteral("differential"), c.differential);
        cfgObj.insert(QStringLiteral("chA"), c.chA);
        cfgObj.insert(QStringLiteral("chB"), c.chB);
        cfgObj.insert(QStringLiteral("bitrate"), c.bitrate);
        cfgObj.insert(QStringLiteral("highThreshV"), c.highThreshV);
        cfgObj.insert(QStringLiteral("lowThreshV"), c.lowThreshV);
        cfgObj.insert(QStringLiteral("hysteresisV"), c.hysteresisV);
        cfgObj.insert(QStringLiteral("checkTransactionRules"), c.checkTransactionRules);
        cfgObj.insert(QStringLiteral("radix"), int(c.radix));
        break;
    }
    }
    if (!busKey.isEmpty()) {
        props.append(TdmsProperty::fromString(QStringLiteral("wd_decode_bus"), busKey));
        props.append(TdmsProperty::fromString(
            QStringLiteral("wd_decode_json"),
            QString::fromUtf8(QJsonDocument(cfgObj).toJson(QJsonDocument::Compact))));
    }
    return props;
}

QString writeTdmsSnaps(const QString &path,
                       const QVector<ExportChannelSnap> &snaps,
                       int commonCount,
                       bool allInt16,
                       bool hasTrigger,
                       const WaveFileTrigger &trigger,
                       double t0Point,
                       const QString &boardModel,
                       const std::atomic_bool *cancel,
                       const std::function<void(int)> &onPercent,
                       const QVector<TdmsProperty> &extraRootProps = {})
{
    const qint64 nowUtcNs = QDateTime::currentMSecsSinceEpoch() * 1000000LL;
    QVector<TdmsChannelDef> defs;
    defs.reserve(snaps.size());
    for (const auto &s : snaps) {
        TdmsChannelDef def;
        def.name = s.tdmsName;
        def.unitString = s.unit;
        def.sampleRateHz = s.sampleRate > 0.0 ? s.sampleRate : 1000000.0;
        def.startUtcEpochNs = nowUtcNs;
        if (hasTrigger)
            def.startOffsetSec = -double(trigger.point) / def.sampleRateHz;
        else if (t0Point > 0.0 && t0Point < double(commonCount))
            def.startOffsetSec = -t0Point / def.sampleRateHz;

        def.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("channel_index"), s.ch));
        def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("range_vpp"), s.cparams.rangeVpp));
        def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("probe"), s.cparams.probe));
        def.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("card_range"), quint32(s.cparams.cardRange)));
        if (s.displayVoltPerDiv > 0.0)
            def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("wd_display_vdiv"), s.displayVoltPerDiv));
        def.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("wd_display_offset_v"), s.displayOffsetV));
        if (!s.alias.isEmpty())
            def.extraProps.append(TdmsProperty::fromString(QStringLiteral("channel_alias"), s.alias));

        if (allInt16) {
            def.sampleType = TdmsSampleType::Int16;
            def.scaleVPerLsb = ScopeDsp::effectiveScale(s.cparams);
            def.offsetV = s.cparams.offsetV;
            def.applyNiLinearScale = true;
        } else {
            def.sampleType = TdmsSampleType::Float64;
            def.applyNiLinearScale = false;
        }
        defs.append(def);
    }

    TdmsWriter writer;
    TdmsFileMeta meta;
    meta.author = QStringLiteral("WDScope V4");
    meta.boardModel = boardModel;
    meta.timeSource = QStringLiteral("pc_sync");
    meta.timeScale = QStringLiteral("UTC");
    if (hasTrigger) {
        meta.extraProps.append(TdmsProperty::fromInt64(QStringLiteral("trigger_point"), qint64(trigger.point)));
        meta.extraProps.append(TdmsProperty::fromInt32(QStringLiteral("trigger_channel"), trigger.source));
        meta.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("trigger_edge"), quint32(trigger.edge)));
        meta.extraProps.append(TdmsProperty::fromDouble(QStringLiteral("trigger_level_v"), double(trigger.levelUv) / 1000000.0));
        meta.extraProps.append(TdmsProperty::fromBool(QStringLiteral("trigger_channel_mode"), trigger.channelTrigger));
        meta.extraProps.append(TdmsProperty::fromUInt32(QStringLiteral("trigger_event"), quint32(trigger.event)));
    }
    for (const TdmsProperty &rp : extraRootProps)
        meta.extraProps.append(rp);

    QString error;
    if (!writer.open(path, meta, QStringLiteral("Waveforms"), defs, &error))
        return error.isEmpty() ? QStringLiteral("无法创建 TDMS 文件") : error;

    constexpr int kSegPts = 1024 * 1024;
    int lastPct = -1;
    for (int off = 0; off < commonCount; off += kSegPts) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            writer.cancel();
            return QStringLiteral("已取消");
        }
        const int cnt = qMin(kSegPts, commonCount - off);
        if (allInt16) {
            QVector<const qint16 *> ptrs;
            ptrs.reserve(snaps.size());
            for (const auto &s : snaps) {
                const int base = s.raw.size() - commonCount + off;
                ptrs.append(s.raw.constData() + base);
            }
            if (!writer.writeInt16Segment(ptrs, quint64(cnt), &error)) {
                writer.cancel();
                return error.isEmpty() ? QStringLiteral("TDMS 写入失败") : error;
            }
        } else {
            QVector<QVector<double>> chunkVecs(snaps.size());
            QVector<const double *> ptrs;
            ptrs.reserve(snaps.size());
            for (int i = 0; i < snaps.size(); ++i) {
                const auto &s = snaps.at(i);
                if (!s.processed.isEmpty()) {
                    const int base = s.processed.size() - commonCount + off;
                    ptrs.append(s.processed.constData() + base);
                } else {
                    const int base = s.raw.size() - commonCount + off;
                    int settle = 0;
                    if (s.cparams.bwLimitHz > 0 && s.cparams.sampleRate > 0.0)
                        settle = qBound(64, int(std::ceil(3.0 * s.cparams.sampleRate / double(s.cparams.bwLimitHz))), 16384);
                    else if (s.procMode == AcqProcessMode::HiRes)
                        settle = 32;
                    const int sliceLo = qMax(0, base - settle);
                    const int sliceHi = qMin(s.raw.size(), base + cnt + 16);
                    QVector<double> tmp = ScopeDsp::conditionSamples(
                        s.raw.constData() + sliceLo, sliceHi - sliceLo, s.cparams);
                    if (s.procMode == AcqProcessMode::HiRes)
                        tmp = ScopeDsp::applyHiRes(tmp, qBound(4, s.raw.size() / 400, 16));
                    chunkVecs[i] = tmp.mid(base - sliceLo, cnt);
                    ptrs.append(chunkVecs[i].constData());
                }
            }
            if (!writer.writeDoubleSegment(ptrs, quint64(cnt), &error)) {
                writer.cancel();
                return error.isEmpty() ? QStringLiteral("TDMS 写入失败") : error;
            }
        }
        if (onPercent) {
            const int pct = qBound(0, int((qint64(off + cnt) * 100LL) / commonCount), 100);
            if (pct != lastPct) {
                lastPct = pct;
                onPercent(pct);
            }
        }
    }
    if (!writer.close(&error))
        return error.isEmpty() ? QStringLiteral("TDMS 收尾失败") : error;
    return {};
}
} // namespace

bool MainWindow::exportTdmsToFile(const QString &filePath, QString *errOut)
{
    WaveformModel *model = currentModel();
    if (!model) {
        if (errOut) *errOut = QStringLiteral("没有可导出的视图");
        return false;
    }
    auto channels = displayedChannelsForPlot(model, activePlot());
    if (channels.isEmpty()) channels = model->enabledChannels();
    if (channels.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("无样点数据可导出");
        return false;
    }
    double sampleRate = 0.0, t0Point = 0.0;
    int commonCount = 0;
    const auto snaps = snapshotChannelsForExport(model, channels, sampleRate, t0Point, commonCount);
    if (snaps.isEmpty() || commonCount <= 0) {
        if (errOut) *errOut = QStringLiteral("无样点数据可导出");
        return false;
    }
    bool allInt16 = true;
    for (const auto &s : snaps) {
        if (!s.canExportInt16Tdms()) { allInt16 = false; break; }
    }
    bool hasTrigger = false;
    WaveFileTrigger trig{};
    const auto &capture = model->completedCapture();
    if (capture.received && commonCount == capture.received) {
        hasTrigger = true;
        trig = capture.trigger;
    } else if (model == m_replayModel && m_replayFileTriggerValid) {
        hasTrigger = true;
        trig = m_replayFileTrigger;
    }
    const QString boardModel = (connectedBoardId() == FRAME_BOARD_ID_WD7104)
        ? QStringLiteral("WD7104") : QStringLiteral("WD6522");
    const QVector<TdmsProperty> protoProps =
        buildProtocolTdmsRootProps(m_protocolController, m_protocolDock && !m_protocolDock->isHidden());
    const QString err = writeTdmsSnaps(filePath, snaps, commonCount, allInt16,
                                       hasTrigger, trig, t0Point, boardModel, nullptr, {}, protoProps);
    if (!err.isEmpty()) {
        if (errOut) *errOut = err;
        return false;
    }
    return true;
}

bool MainWindow::exportCsvToFile(const QString &filePath, quint64 firstPoint, quint64 endPoint,
                                 bool hasRange, QString *errOut)
{
    WaveformModel *model = currentModel();
    WaveformWidget *plot = activePlot();
    if (!model || !plot) {
        if (errOut) *errOut = QStringLiteral("没有可导出的视图");
        return false;
    }

    QList<int> chs = displayedChannelsForPlot(model, plot);
    if (chs.isEmpty()) chs = model->enabledChannels();
    if (chs.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("没有可导出的通道数据");
        return false;
    }

    double sampleRate = 0.0, t0Point = 0.0;
    int commonPoints = 0;
    const auto snaps = snapshotChannelsForExport(model, chs, sampleRate, t0Point, commonPoints);
    if (snaps.isEmpty() || commonPoints <= 0 || sampleRate <= 0.0) {
        if (errOut) *errOut = QStringLiteral("无样点数据可导出");
        return false;
    }

    int lo = 0;
    int hi = commonPoints;
    if (hasRange) {
        lo = qBound(0, int(qMin<quint64>(firstPoint, quint64(commonPoints))), commonPoints);
        hi = qBound(lo, int(qMin<quint64>(endPoint, quint64(commonPoints))), commonPoints);
    }
    if (hi <= lo) {
        if (errOut) *errOut = QStringLiteral("选定区间无样点");
        return false;
    }

    const QString err = writeCsvSnapsStreamed(filePath, snaps, lo, hi, sampleRate, t0Point, nullptr, {});
    if (!err.isEmpty()) {
        if (errOut) *errOut = err;
        return false;
    }
    return true;
}

void MainWindow::exportTdms()
{
    if (m_stack->currentWidget() == m_replayPage && m_replayBrowser->currentWidget() == m_recordPanel) {
        m_recordPanel->exportSelectionTdms();
        return;
    }
    auto *model = currentModel();
    auto channels = displayedChannelsForPlot(model, activePlot());
    if (channels.isEmpty()) channels = model->enabledChannels();
    if (!model || channels.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("无样点数据可导出"), 5000);
        return;
    }
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出 NI TDMS 波形"),
        QStringLiteral("scope_%1.tdms").arg(QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss")),
        QStringLiteral("NI TDMS 波形 (*.tdms)"));
    if (path.isEmpty()) return;

    double sampleRate = 0.0, t0Point = 0.0;
    int commonCount = 0;
    const auto snaps = snapshotChannelsForExport(model, channels, sampleRate, t0Point, commonCount);
    if (snaps.isEmpty() || commonCount <= 0) {
        statusBar()->showMessage(QStringLiteral("无样点数据可导出"), 5000);
        return;
    }

    bool allInt16 = true;
    for (const auto &s : snaps) {
        if (!s.canExportInt16Tdms()) { allInt16 = false; break; }
    }

    bool hasTrigger = false;
    WaveFileTrigger trig{};
    const auto &capture = model->completedCapture();
    if (capture.received && commonCount == capture.received) {
        hasTrigger = true;
        trig = capture.trigger;
    } else if (model == m_replayModel && m_replayFileTriggerValid) {
        hasTrigger = true;
        trig = m_replayFileTrigger;
    }
    const QString boardModel = (connectedBoardId() == FRAME_BOARD_ID_WD7104)
        ? QStringLiteral("WD7104") : QStringLiteral("WD6522");

    auto cancel = std::make_shared<std::atomic_bool>(false);
    QProgressDialog dlg(QStringLiteral("正在导出 NI TDMS（%1 通道，%2 点/通道）...")
                            .arg(snaps.size()).arg(commonCount),
                        QStringLiteral("取消"), 0, 100, this);
    dlg.setWindowTitle(QStringLiteral("导出 NI TDMS 波形"));
    dlg.setWindowModality(Qt::WindowModal);
    dlg.setMinimumDuration(200);
    connect(&dlg, &QProgressDialog::canceled, this, [cancel]() {
        cancel->store(true, std::memory_order_relaxed);
    });

    QPointer<QProgressDialog> dlgPtr(&dlg);
    QFutureWatcher<QString> watcher;
    QEventLoop loop;
    connect(&watcher, &QFutureWatcher<QString>::finished, &loop, &QEventLoop::quit);

    const QVector<TdmsProperty> protoProps =
        buildProtocolTdmsRootProps(m_protocolController, m_protocolDock && !m_protocolDock->isHidden());
    watcher.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
        [path, snaps, commonCount, allInt16, hasTrigger, trig, t0Point, boardModel, cancel, dlgPtr, protoProps]() -> QString {
            return writeTdmsSnaps(path, snaps, commonCount, allInt16, hasTrigger, trig, t0Point, boardModel,
                                  cancel.get(), [dlgPtr](int pct) {
                if (!dlgPtr) return;
                QMetaObject::invokeMethod(dlgPtr, [dlgPtr, pct]() {
                    if (dlgPtr) dlgPtr->setValue(pct);
                }, Qt::QueuedConnection);
            }, protoProps);
        }));
    loop.exec();
    dlg.close();

    const QString error = watcher.result();
    if (error == QLatin1String("已取消")) {
        statusBar()->showMessage(QStringLiteral("已取消 TDMS 导出"), 3000);
        return;
    }
    if (!error.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("TDMS 导出失败"), error);
        return;
    }
    statusBar()->showMessage(QStringLiteral("已导出 NI TDMS（%1）：%2")
                                 .arg(allInt16 ? QStringLiteral("Int16+线性标定") : QStringLiteral("Float64"), path),
                             5000);
    ScopeToast::showToast(this,
                          QStringLiteral("已导出 NI TDMS 波形：%1").arg(QFileInfo(path).fileName()),
                          ScopeToast::Level::Success, 3000);
}

void MainWindow::exportCsv()
{
    if (m_stack->currentWidget() == m_replayPage && m_replayBrowser->currentWidget() == m_recordPanel) {
        m_recordPanel->exportSelectionCsv();
        return;
    }
    WaveformModel *model = currentModel();
    WaveformWidget *plot = activePlot();
    if (!model || !plot) return;

    QList<int> chs = displayedChannelsForPlot(model, plot);
    if (chs.isEmpty()) chs = model->enabledChannels();
    quint64 availablePts = 0;
    double rate = 500000.0;
    if (!chs.isEmpty()) {
        const auto &cd = model->channel(chs.first());
        rate = model->completedCapture().received ? model->completedCapture().sampleRate : cd.sampleRate;
        availablePts = !cd.samples.isEmpty() ? quint64(cd.samples.size())
            : (cd.ring ? quint64(cd.ring->available()) : 0);
    }

    quint64 first = 0, end = availablePts;
    bool hasRange = false;
    const auto rangeMode = m_measureRangeCombo
        ? static_cast<WaveformWidget::MeasureRange>(m_measureRangeCombo->currentIndex())
        : WaveformWidget::MeasureRange::Whole;
    if (rangeMode == WaveformWidget::MeasureRange::Cursors || rangeMode == WaveformWidget::MeasureRange::View) {
        const auto pr = plot->pointRange(rangeMode, availablePts, rate);
        if (pr.end > pr.first) {
            first = pr.first;
            end = pr.end;
            hasRange = true;
        }
    } else if (availablePts > 200000) {
        const auto choice = QMessageBox::question(
            this, QStringLiteral("大数据量 CSV 导出"),
            QStringLiteral("当前共有 %1 个样点/通道，是否只导出当前视窗可见区间？（选「否」导出全部样点）")
                .arg(availablePts),
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel);
        if (choice == QMessageBox::Cancel) return;
        if (choice == QMessageBox::Yes) {
            const auto pr = plot->pointRange(WaveformWidget::MeasureRange::View, availablePts, rate);
            if (pr.end > pr.first) { first = pr.first; end = pr.end; hasRange = true; }
        }
    }

    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出 CSV 表格"),
        QStringLiteral("scope_%1.csv").arg(QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss")),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;

    double sampleRate = 0.0, t0Point = 0.0;
    int commonPoints = 0;
    const auto snaps = snapshotChannelsForExport(model, chs, sampleRate, t0Point, commonPoints);
    if (snaps.isEmpty() || commonPoints <= 0 || sampleRate <= 0.0) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), QStringLiteral("无样点数据可导出"));
        return;
    }
    int lo = 0;
    int hi = commonPoints;
    if (hasRange) {
        lo = qBound(0, int(qMin<quint64>(first, quint64(commonPoints))), commonPoints);
        hi = qBound(lo, int(qMin<quint64>(end, quint64(commonPoints))), commonPoints);
    }
    if (hi <= lo) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), QStringLiteral("选定区间无样点"));
        return;
    }

    auto cancel = std::make_shared<std::atomic_bool>(false);
    QProgressDialog dlg(QStringLiteral("正在流式导出 CSV（%1 通道，%2 点/通道）...")
                            .arg(snaps.size()).arg(hi - lo),
                        QStringLiteral("取消"), 0, 100, this);
    dlg.setWindowTitle(QStringLiteral("导出 CSV 表格"));
    dlg.setWindowModality(Qt::WindowModal);
    dlg.setMinimumDuration(200);
    connect(&dlg, &QProgressDialog::canceled, this, [cancel]() {
        cancel->store(true, std::memory_order_relaxed);
    });

    QPointer<QProgressDialog> dlgPtr(&dlg);
    QFutureWatcher<QString> watcher;
    QEventLoop loop;
    connect(&watcher, &QFutureWatcher<QString>::finished, &loop, &QEventLoop::quit);

    watcher.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
        [path, snaps, lo, hi, sampleRate, t0Point, cancel, dlgPtr]() -> QString {
            return writeCsvSnapsStreamed(path, snaps, lo, hi, sampleRate, t0Point, cancel.get(),
                [dlgPtr](int pct) {
                    if (!dlgPtr) return;
                    QMetaObject::invokeMethod(dlgPtr, [dlgPtr, pct]() {
                        if (dlgPtr) dlgPtr->setValue(pct);
                    }, Qt::QueuedConnection);
                });
        }));
    loop.exec();
    dlg.close();

    const QString err = watcher.result();
    if (err == QLatin1String("已取消")) {
        statusBar()->showMessage(QStringLiteral("已取消 CSV 导出"), 3000);
        return;
    }
    if (!err.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), err);
        return;
    }
    statusBar()->showMessage(QStringLiteral("已导出 CSV：%1").arg(path), 5000);
}

QString MainWindow::screenshotWatermarkText() const
{
    const WaveformWidget *plot = activePlot();
    const double tScaleMs = plot ? plot->timeScaleMs() : activeTimeScaleMs();
    QString modeTag;
    QString rateText;
    if (m_stack && m_stack->currentWidget() == m_livePage) {
        modeTag = m_recordingMode ? QStringLiteral("存储模式") : QStringLiteral("示波模式");
        rateText = m_sampleRateCombo ? m_sampleRateCombo->currentText() : QStringLiteral("--");
    } else if (m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel) {
        const auto *rec = plot ? plot->replayRecord() : nullptr;
        modeTag = rec ? QStringLiteral("设备记录 #%1").arg(rec->info.recordId)
                      : QStringLiteral("设备记录回放");
        const double rate = (rec && rec->info.sampleRate > 0) ? double(rec->info.sampleRate) : 0.0;
        rateText = rate > 0.0 ? ScopeDsp::formatSiValue(rate, QStringLiteral("Hz"), 4)
                              : QStringLiteral("--");
    } else {
        modeTag = QStringLiteral("文件回放");
        double rate = 0.0;
        if (m_replayModel) {
            const auto en = m_replayModel->enabledChannels();
            if (!en.isEmpty()) rate = m_replayModel->channel(en.first()).sampleRate;
        }
        rateText = rate > 0.0 ? ScopeDsp::formatSiValue(rate, QStringLiteral("Hz"), 4)
                              : QStringLiteral("--");
    }
    return QStringLiteral("加固型分布式存储示波器   |   %1   |   %2   |   采样率 %3   |   时基 %4 ms/div")
        .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss"), modeTag, rateText)
        .arg(tScaleMs, 0, 'g', 4);
}

QImage MainWindow::renderWaveformScreenshot() const
{
    QWidget *target = (m_stack->currentWidget() == m_livePage) ? m_liveCaptureBox : m_replayCaptureBox;
    if (!target) target = currentPlotArea();
    if (!target) return QImage();

    const QPixmap snap = target->grab();
    QImage out(snap.width(), snap.height() + 26, QImage::Format_ARGB32_Premultiplied);
    out.fill(QColor(0x0A, 0x0E, 0x17));
    QPainter p(&out);
    p.drawPixmap(0, 0, snap);

    p.fillRect(0, snap.height(), out.width(), 26, QColor(0x13, 0x1A, 0x26));
    p.setPen(QColor("#2A394C"));
    p.drawLine(0, snap.height(), out.width(), snap.height());
    p.setPen(QColor("#9FB0C7"));
    QFont f = p.font();
    f.setPointSize(9);
    p.setFont(f);
    p.drawText(QRect(10, snap.height(), out.width() - 20, 26), Qt::AlignLeft | Qt::AlignVCenter,
               screenshotWatermarkText());
    return out;
}

void MainWindow::exportScreenshot()
{
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("保存波形截图"),
        QStringLiteral("scope_%1.png").arg(QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss")),
        QStringLiteral("PNG 图片 (*.png)"));
    if (path.isEmpty()) return;
    const QImage img = renderWaveformScreenshot();
    if (img.isNull() || !img.save(path, "PNG")) {
        QMessageBox::warning(this, QStringLiteral("保存失败"), QStringLiteral("无法写入 PNG 截图文件"));
        return;
    }
    statusBar()->showMessage(QStringLiteral("已保存波形截图：%1").arg(path), 5000);
    ScopeToast::showToast(this,
                          QStringLiteral("已保存高清波形截图：%1").arg(QFileInfo(path).fileName()),
                          ScopeToast::Level::Success, 2800);
}

void MainWindow::fitReplayView()
{
    if (!m_replayPlotArea) return;
    if (isScopeAll()) {
        for (auto *w : m_replayPlotArea->widgets())
            if (w) w->fitReplayToWindow();
    } else if (auto *w = m_replayPlotArea->activeWidget()) {
        w->fitReplayToWindow();
    }
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    refreshScopeSummary();
}

void MainWindow::enterReplayBrowserMode()
{
    if (m_stack && m_stack->currentWidget() == m_replayPage) {
        updateAcquisitionControls();
        return;
    }
    const bool hasFile = m_replayTree && m_replayTree->topLevelItemCount() > 0;
    const bool hasRecord = m_recordPanel && m_recordPanel->hasLoadedRecords();
    if (hasFile || hasRecord) {
        m_stack->setCurrentWidget(m_replayPage);
        updateAcquisitionControls();
        return;
    }
    openStoredRecord();
}

void MainWindow::openReplay()
{
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("打开波形回放"), QString(),
        QStringLiteral("通用波形文件 (*.tdms *.csv);;"
                       "NI TDMS 波形 (*.tdms);;CSV 波形表格 (*.csv);;"
                       "设备记录/历史兼容 (record.json *.bin *.raw);;"
                       "所有文件 (*.*)"));
    if (!path.isEmpty()) enterReplayMode(path);
}

void MainWindow::openStoredRecord()
{
    const QSettings settings;
    const QString share = settings.value(QStringLiteral("network/share"), m_sharePath).toString();
    const QString address = settings.value(QStringLiteral("network/address"), m_deviceAddress).toString();
    if (remoteShares().isEmpty())
        refreshRemoteShares(address);
    openStoredRecordAt(share.isEmpty() ? QStringLiteral("//%1/WD6522_RECORDS").arg(address) : share, 0, false);
}

void MainWindow::openHttpRecord()
{
    QString host = m_comm && m_comm->isConnected() && !m_comm->isLocalBackend()
        ? m_comm->peerAddress().toString().trimmed()
        : QSettings().value(QStringLiteral("network/address"), m_deviceAddress).toString().trimmed();
    // Strip optional :port if user stored ip:port (or [ipv6]:port) in network/address.
    if (host.startsWith(QLatin1Char('['))) {
        const int closeBracket = host.indexOf(QLatin1Char(']'));
        if (closeBracket > 1)
            host = host.mid(1, closeBracket - 1).trimmed();
    } else if (host.count(QLatin1Char(':')) == 1) {
        host = host.left(host.indexOf(QLatin1Char(':'))).trimmed();
    }
    if (host.isEmpty()) {
        const QString msg = QStringLiteral("HTTP 记录地址为空，请先在连接设置中填写设备 IP");
        statusBar()->showMessage(msg, 4000);
        ScopeToast::showToast(this, msg, ScopeToast::Level::Warning, 3500);
        return;
    }
    QUrl root;
    root.setScheme(QStringLiteral("http"));
    root.setHost(host);
    root.setPort(9088);
    QString err;
    if (!openStoredRecordAt(root.toString(), 0, false, &err)) {
        const QString msg = err.isEmpty() ? QStringLiteral("打开 HTTP 记录服务失败：%1").arg(root.toString()) : err;
        statusBar()->showMessage(msg, 5000);
        ScopeToast::showToast(this, msg, ScopeToast::Level::Warning, 4000);
    }
}

void MainWindow::openLocalRecordDirectory()
{
    const QSettings settings;
    const QString initial = settings.value(QStringLiteral("replay/lastDownloadDir"),
                                           QDir::homePath()).toString();
    const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("打开本地记录目录"), initial);
    if (dir.isEmpty()) return;
    openStoredRecordAt(dir, 0, true);
}

bool MainWindow::openStoredRecordAt(const QString &root, quint32 round, bool autoOpenSingle, QString *errOut)
{
    const QString trimmed = root.trimmed();
    if (trimmed.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("记录目录为空");
        return false;
    }
    const bool isNetworkUnc = trimmed.startsWith(QLatin1String("//")) || trimmed.startsWith(QLatin1String("\\\\"));
    const bool http = HttpRangeRecordClient::isHttp(trimmed);
    if (http && HttpRangeRecordClient::parseHttpRootUrl(trimmed).isEmpty()) {
        if (errOut) *errOut = QStringLiteral("HTTP 记录地址无效");
        return false;
    }
    if (!http && !isNetworkUnc && !QFileInfo(trimmed).isDir()) {
        if (errOut) *errOut = QStringLiteral("记录目录不存在：%1").arg(trimmed);
        return false;
    }
    m_recordPanel->bindPlot(m_replayPlotArea->activeWidget());
    m_recordPanel->setMeasurementRange(m_measureRangeCombo ? m_measureRangeCombo->currentIndex() : 0);
    m_replayBrowser->setCurrentWidget(m_recordPanel);
    if (m_channelsDock) m_channelsDock->show();
    m_replayParamPanel->setTriggerConfiguration(true, QStringLiteral("触发参数取自记录"));
    m_stack->setCurrentWidget(m_replayPage);
    updateAcquisitionControls();
    m_recordPanel->openRoot(trimmed, autoOpenSingle, round);
    m_eyePanel->requestRefresh();
    updateMeasurements();
    return true;
}

void MainWindow::enterReplayMode(const QString &filePath)
{
    QString err;
    if (!openReplayFile(filePath, &err))
        QMessageBox::warning(this, QStringLiteral("打开失败"), err);
}

bool MainWindow::openReplayFile(const QString &filePath, QString *errOut)
{
    if (HttpRangeRecordClient::isHttp(filePath))
        return openStoredRecordAt(filePath, 0, true, errOut);
    const QFileInfo fi(filePath);
    if (!fi.exists()) {
        if (errOut) *errOut = QStringLiteral("文件或目录不存在：%1").arg(filePath);
        return false;
    }
    if (fi.isDir())
        return openStoredRecordAt(fi.absoluteFilePath(), 0, true, errOut);

    if (fi.fileName().compare(QStringLiteral("record.json"), Qt::CaseInsensitive) == 0)
        return openStoredRecordAt(fi.absolutePath(), 0, true, errOut);

    const QString suffix = fi.suffix().toLower();
    if (suffix == QLatin1String("tdms") || TdmsReader::isTdmsFile(filePath))
        return enterTdmsReplayMode(filePath, errOut);
    if (suffix == QLatin1String("csv"))
        return enterCsvReplayMode(filePath, errOut);
    if (suffix == QLatin1String("raw"))
        return enterRawReplayMode(filePath, errOut);

    {
        QFile probe(filePath);
        if (probe.open(QIODevice::ReadOnly)) {
            const QByteArray magic = probe.read(4);
            probe.close();
            if (magic == QByteArrayLiteral("WD22")) {
                const QDir dir = fi.dir();
                if (QFileInfo::exists(dir.filePath(QStringLiteral("record.json"))))
                    return openStoredRecordAt(fi.absolutePath(), 0, true, errOut);
                if (dir.dirName().startsWith(QLatin1String("round-"))) {
                    bool ok = false;
                    const quint32 round = dir.dirName().mid(6).toUInt(&ok);
                    QDir parent(dir);
                    if (ok && round > 0 && parent.cdUp() &&
                        QFileInfo::exists(parent.filePath(QStringLiteral("record.json"))))
                        return openStoredRecordAt(parent.absolutePath(), round, true, errOut);
                }
                return enterSegmentReplayMode(filePath, errOut);
            }
        }
    }

    SmbFileDataSource src;
    QString err;
    if (!src.open(filePath, &err)) {
        if (errOut) *errOut = err;
        return false;
    }
    WdFileHdr hdr = src.header();
    QVector<QVector<qint16>> samples(WD_MAX_CH);
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (!(hdr.chMask & (1u << ch))) continue;
        QByteArray data = src.readChannelData(ch, &err);
        if (data.isEmpty()) {
            if (errOut) *errOut = err;
            return false;
        }
        samples[ch].resize(data.size() / 2);
        std::memcpy(samples[ch].data(), data.constData(), data.size());
    }
    m_recordPanel->closeRecord();
    m_replayBrowser->setCurrentWidget(m_fileReplayPane);
    if (m_channelsDock) m_channelsDock->show();
    m_replayModel->clearAllBuffers();
    WaveFileTrigger trigger{};
    const bool hasTrigger = DataParser::readWaveFileTrigger(hdr, trigger);
    m_replayFileTriggerValid = hasTrigger;
    m_replayFileTrigger = trigger;
    m_replayParamPanel->setTriggerConfiguration(hasTrigger,
        hasTrigger ? QStringLiteral("触发参数取自导出波形") : QString());
    const QSignalBlocker channelsChanged(m_replayTree);
    m_replayTree->clear();
    std::array<QString, 32> dirChannelNames{};
    readSmbDirectoryChannelNames(fi.absolutePath(), dirChannelNames);
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        if (hdr.chMask & (1u << ch)) {
            ChannelData &channel = m_replayModel->channelWritable(ch);
            channel.sampleRate = hdr.sps[ch] > 0.0 ? hdr.sps[ch] : 500000.0;
            channel.rangeVpp = hdr.rangeVpp[ch] > 0.0 ? hdr.rangeVpp[ch] : 5.0;
            channel.probe = hdr.probe[ch] > 0.0 ? hdr.probe[ch] : 1.0;
            channel.cardRange = hdr.rsvd[0] <= 2 ? hdr.rsvd[0] : 0;
            channel.unit = QStringLiteral("V");
            channel.alias = dirChannelNames[size_t(ch)];
            channel.samples = std::move(samples[ch]);
            channel.offlineData = true;
        }
        auto &channel = m_replayModel->channelWritable(ch);
        channel.enabled = channel.visible = (hdr.chMask & (1u << ch)) != 0;
        if (channel.enabled) {
            auto *item = new QTreeWidgetItem(m_replayTree, {channel.displayName(ch)});
            item->setIcon(0, ScopeIcons::colorSwatch(channel.color, 10));
            item->setData(0, Qt::UserRole, ch);
            item->setCheckState(0, Qt::Checked);
        }
    }
    const double sampleRate = m_replayModel->channel(qCountTrailingZeroBits(hdr.chMask)).sampleRate;
    if (m_fileReplayInfoLabel) {
        m_fileReplayInfoLabel->setText(QStringLiteral("%1\n%2 路 · %3 · %4 点/路")
            .arg(fi.fileName())
            .arg(qPopulationCount(hdr.chMask))
            .arg(ScopeDsp::formatSiValue(sampleRate, QStringLiteral("Hz"), 4))
            .arg(hdr.sampCount));
    }
    if (hasTrigger) {
        m_replayModel->setCaptureEndMs((qint64(hdr.sampCount) - trigger.point) * 1000.0 / sampleRate);
        const double levelV = trigger.levelUv / 1000000.0;
        m_replayModel->setTrigMode(trigger.channelTrigger ? TrigMode::Channel : TrigMode::Software);
        if (trigger.source >= 0) m_replayModel->setTrigSource(trigger.source);
        if (trigger.edge) m_replayModel->setTrigEdge(trigger.edge == 1 ? TrigEdge::Falling : TrigEdge::Rising);
        m_replayModel->setTrigLevel(levelV);
        m_replayPlotArea->applyTriggerLevel(levelV);
        m_replayParamPanel->syncTriggerUi(static_cast<int>(m_replayModel->trigMode()), trigger.source,
                                          static_cast<int>(m_replayModel->trigEdge()), levelV);
    } else {
        m_replayModel->setCaptureEndMs(0.0);
    }
    m_replayPlotArea->applyChannelMask(hdr.chMask);
    for (auto *plot : m_replayPlotArea->widgets()) {
        plot->setTriggerLevelEditable(!hasTrigger);
        if (hasTrigger)
            plot->setTimeScaleMs(hdr.sampCount * 100.0 / sampleRate);
        plot->setTimeOffsetMs(0);
    }
    if (auto *plot = m_replayPlotArea->activeWidget())
        plot->setFocusChannel(qCountTrailingZeroBits(hdr.chMask));
    m_replayModel->notifyDataArrived(hdr.chMask, 0, hdr.sampCount);
    m_stack->setCurrentWidget(m_replayPage);
    updateAcquisitionControls();
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    updateMeasurements();
    const QString event = hasTrigger && trigger.event ? QStringLiteral(" · ") + triggerEventText(trigger.event) : QString();
    statusBar()->showMessage(QStringLiteral("回放文件已加载：") + filePath + event, 5000);
    return true;
}

bool MainWindow::enterTdmsReplayMode(const QString &filePath, QString *errOut)
{
    const TdmsReadResult tdms = TdmsReader::readFile(filePath, WD_RING_SAMPLES);
    if (!tdms.valid || tdms.channels.isEmpty()) {
        if (errOut) *errOut = tdms.error.isEmpty() ? QStringLiteral("TDMS 文件无有效通道数据") : tdms.error;
        return false;
    }

    m_recordPanel->closeRecord();
    m_replayBrowser->setCurrentWidget(m_fileReplayPane);
    if (m_channelsDock) m_channelsDock->show();
    m_replayModel->clearAllBuffers();

    WaveFileTrigger trig{};
    const bool hasTrigger = tdms.hasTrigger;
    if (hasTrigger) {
        trig.point = qint32(qBound<qint64>(0, tdms.triggerPoint, std::numeric_limits<qint32>::max()));
        trig.channelTrigger = tdms.triggerChannelMode;
        trig.source = tdms.triggerChannel;
        trig.edge = tdms.triggerEdge;
        trig.levelUv = qint32(std::llround(tdms.triggerLevelV * 1000000.0));
        trig.event = tdms.triggerEvent;
    }
    m_replayFileTriggerValid = hasTrigger;
    m_replayFileTrigger = trig;

    QString trigNote;
    if (!tdms.errorType.isEmpty()) {
        trigNote = tdms.errorSummary.isEmpty()
            ? QStringLiteral("异常抓捕 · %1").arg(tdms.errorType)
            : QStringLiteral("异常抓捕 · %1 (%2)").arg(tdms.errorType, tdms.errorSummary);
    } else if (hasTrigger) {
        trigNote = QStringLiteral("触发零点取自 TDMS 波形属性");
    }
    m_replayParamPanel->setTriggerConfiguration(hasTrigger, trigNote);

    const QSignalBlocker channelsChanged(m_replayTree);
    m_replayTree->clear();
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        auto &cd = m_replayModel->channelWritable(ch);
        cd.enabled = false;
        cd.visible = false;
        cd.alias.clear();
        cd.unit = QStringLiteral("V");
        cd.offsetV = 0.0;
        cd.inverted = false;
    }

    quint32 chMask = 0;
    int pointCount = 0;
    double primaryRate = 0.0;

    for (const TdmsChannelData &src : tdms.channels) {
        const int loadedN = src.loadedPointCount();
        if (loadedN <= 0) continue;

        int ch = src.channelIndex;
        if (ch < 0 || ch >= WD_MAX_CH || (chMask & (1u << ch))) {
            ch = -1;
            for (int c = 0; c < WD_MAX_CH; ++c) {
                if (!(chMask & (1u << c))) { ch = c; break; }
            }
        }
        if (ch < 0 || ch >= WD_MAX_CH) break;

        chMask |= (1u << ch);
        pointCount = qMax(pointCount, loadedN);
        const double rate = (src.sampleRateHz > 0.0 && std::isfinite(src.sampleRateHz))
            ? src.sampleRateHz : 1000000.0;
        if (primaryRate <= 0.0) primaryRate = rate;

        ChannelData &cd = m_replayModel->channelWritable(ch);
        cd.sampleRate = rate;
        cd.unit = src.unitString.isEmpty() ? QStringLiteral("V") : src.unitString;
        cd.alias = src.alias;

        double maxAbs = 0.0;
        if (src.isInt16()) {
            cd.samples = src.rawInt16;
            if (src.hasLinearScale && std::isfinite(src.scaleVPerLsb) && src.scaleVPerLsb != 0.0) {
                const double absSlope = std::fabs(src.scaleVPerLsb);
                cd.inverted = (src.scaleVPerLsb < 0.0);
                if (src.hasHardwareRange &&
                    std::fabs(VoltageConverter::makeK(src.rangeVpp, src.probe, src.cardRange) - absSlope)
                        <= absSlope * 1e-4) {
                    cd.rangeVpp = src.rangeVpp;
                    cd.probe = src.probe;
                    cd.cardRange = src.cardRange;
                } else {
                    const double targetFs = absSlope * 32768.0;
                    cd.cardRange = 0;
                    cd.rangeVpp = targetFs;
                    const double effFs = VoltageConverter::effectiveRange(cd.rangeVpp, 0);
                    cd.probe = (effFs > 0.0) ? (targetFs / effFs) : 1.0;
                }
                cd.offsetV = src.offsetV;
            } else {
                cd.cardRange = 0;
                cd.rangeVpp = 32768.0;
                cd.probe = 1.0;
                cd.offsetV = 0.0;
            }
            const double k = VoltageConverter::makeK(cd.rangeVpp, cd.probe, cd.cardRange) * (cd.inverted ? -1.0 : 1.0);
            for (int i = 0; i < cd.samples.size(); ++i)
                maxAbs = qMax(maxAbs, std::fabs(double(cd.samples.at(i)) * k + cd.offsetV));
        } else {
            const QVector<double> phys = src.toPhysicalValues();
            for (double v : phys) maxAbs = qMax(maxAbs, std::fabs(v));
            const double nominalRange = qMax(maxAbs * 1.05, 1e-3);
            const double k = VoltageConverter::makeK(nominalRange, 1.0, 0);
            QVector<qint16> raw(phys.size());
            for (int i = 0; i < phys.size(); ++i)
                raw[i] = static_cast<qint16>(qBound(-32767.0, std::round(phys.at(i) / k), 32767.0));
            cd.samples = std::move(raw);
            cd.rangeVpp = nominalRange;
            cd.probe = 1.0;
            cd.cardRange = 0;
            cd.offsetV = 0.0;
        }

        cd.displayVoltPerDiv = pickNiceVoltPerDiv(maxAbs);
        cd.displayOffsetV = 0.0;
        if (src.properties.contains(QStringLiteral("wd_display_vdiv"))) {
            const double savedVdiv = src.properties.value(QStringLiteral("wd_display_vdiv")).doubleValue;
            if (std::isfinite(savedVdiv) && savedVdiv > 0.0)
                cd.displayVoltPerDiv = qBound(0.001, savedVdiv, 10000.0);
        }
        if (src.properties.contains(QStringLiteral("wd_display_offset_v"))) {
            const double savedOff = src.properties.value(QStringLiteral("wd_display_offset_v")).doubleValue;
            if (std::isfinite(savedOff))
                cd.displayOffsetV = savedOff;
        }
        cd.offlineData = true;
        cd.enabled = true;
        cd.visible = true;

        auto *item = new QTreeWidgetItem(m_replayTree, {cd.displayName(ch)});
        item->setIcon(0, ScopeIcons::colorSwatch(cd.color, 10));
        item->setData(0, Qt::UserRole, ch);
        item->setCheckState(0, Qt::Checked);
    }

    if (!chMask || pointCount <= 0) {
        if (errOut) *errOut = QStringLiteral("TDMS 中无可用通道波形");
        return false;
    }
    if (primaryRate <= 0.0) primaryRate = 1000000.0;

    if (m_fileReplayInfoLabel) {
        QString header = QStringLiteral("%1 (TDMS)").arg(QFileInfo(filePath).fileName());
        if (!tdms.errorType.isEmpty())
            header += QStringLiteral(" · %1").arg(tdms.errorType);
        m_fileReplayInfoLabel->setText(QStringLiteral("%1\n%2 路 · %3 · %4 点/路")
            .arg(header)
            .arg(qPopulationCount(chMask))
            .arg(ScopeDsp::formatSiValue(primaryRate, QStringLiteral("Hz"), 4))
            .arg(pointCount));
    }

    if (hasTrigger) {
        m_replayModel->setCaptureEndMs(double(qint64(pointCount) - tdms.triggerPoint) * 1000.0 / primaryRate);
        m_replayModel->setTrigMode(trig.channelTrigger ? TrigMode::Channel : TrigMode::Software);
        if (trig.source >= 0) m_replayModel->setTrigSource(trig.source);
        if (trig.edge) m_replayModel->setTrigEdge(trig.edge == 1 ? TrigEdge::Falling : TrigEdge::Rising);
        m_replayModel->setTrigLevel(tdms.triggerLevelV);
        m_replayPlotArea->applyTriggerLevel(tdms.triggerLevelV);
        m_replayParamPanel->syncTriggerUi(static_cast<int>(m_replayModel->trigMode()), trig.source,
                                          static_cast<int>(m_replayModel->trigEdge()), tdms.triggerLevelV);
    } else {
        m_replayModel->setCaptureEndMs(0.0);
    }

    m_replayPlotArea->applyChannelMask(chMask);
    for (auto *plot : m_replayPlotArea->widgets()) {
        plot->setTriggerLevelEditable(!hasTrigger);
        plot->setTimeScaleMs(qBound(0.00001, double(pointCount) * 100.0 / primaryRate, 100000.0));
        plot->setTimeOffsetMs(0.0);
    }
    if (auto *plot = m_replayPlotArea->activeWidget())
        plot->setFocusChannel(qCountTrailingZeroBits(chMask));

    m_replayModel->notifyDataArrived(chMask, 0, quint64(pointCount));
    m_stack->setCurrentWidget(m_replayPage);
    if (m_protocolController)
        m_protocolController->onReplayRecordChanged(QString(), 0ULL, 0u);

    const QString decodeBusProp = tdms.rootProperties.contains(QStringLiteral("wd_decode_bus"))
        ? tdms.rootProperties.value(QStringLiteral("wd_decode_bus")).stringValue.trimmed().toLower()
        : tdms.errorBusKind.trimmed().toLower();
    if (!decodeBusProp.isEmpty() && m_protocolController) {
        const QJsonObject cfgObj = tdms.rootProperties.contains(QStringLiteral("wd_decode_json"))
            ? QJsonDocument::fromJson(tdms.rootProperties.value(QStringLiteral("wd_decode_json")).stringValue.toUtf8()).object()
            : QJsonObject();
        DecodeBus targetBus = DecodeBus::Serial;
        QString targetLabel = QStringLiteral("串口");
        bool recognized = true;

        if (decodeBusProp == QLatin1String("serial") || decodeBusProp == QLatin1String("uart")) {
            targetBus = DecodeBus::Serial;
            targetLabel = QStringLiteral("串口");
            if (!cfgObj.isEmpty()) {
                SerialDecoderConfig sc = WorkspacePresetIo::serialConfigFromJson(cfgObj, nullptr);
                if (cfgObj.contains(QStringLiteral("decodeModbusRtu")))
                    sc.decodeModbusRtu = cfgObj.value(QStringLiteral("decodeModbusRtu")).toBool(sc.decodeModbusRtu);
                sc.enabled = true;
                m_protocolController->setConfig(sc, true);
            }
        } else if (decodeBusProp == QLatin1String("spi")) {
            targetBus = DecodeBus::Spi;
            targetLabel = QStringLiteral("SPI");
            if (!cfgObj.isEmpty()) {
                SpiDecoderConfig sp = WorkspacePresetIo::spiConfigFromJson(cfgObj);
                sp.enabled = true;
                m_protocolController->setSpiConfig(sp, true);
            }
        } else if (decodeBusProp == QLatin1String("i2c")) {
            targetBus = DecodeBus::I2c;
            targetLabel = QStringLiteral("I²C");
            if (!cfgObj.isEmpty()) {
                I2cDecoderConfig ic = m_protocolController->i2cConfig();
                ic.enabled = true;
                ic.sclCh = cfgObj.value(QStringLiteral("sclCh")).toInt(ic.sclCh);
                ic.sdaCh = cfgObj.value(QStringLiteral("sdaCh")).toInt(ic.sdaCh);
                ic.sclThreshV = cfgObj.value(QStringLiteral("sclThreshV")).toDouble(ic.sclThreshV);
                ic.sdaThreshV = cfgObj.value(QStringLiteral("sdaThreshV")).toDouble(ic.sdaThreshV);
                ic.hysteresisV = cfgObj.value(QStringLiteral("hysteresisV")).toDouble(ic.hysteresisV);
                ic.includeRwInAddress = cfgObj.value(QStringLiteral("includeRwInAddress")).toBool(ic.includeRwInAddress);
                ic.showBusOverlay = true;
                m_protocolController->setI2cConfig(ic, true);
            }
        } else if (decodeBusProp == QLatin1String("can")) {
            targetBus = DecodeBus::Can;
            targetLabel = QStringLiteral("CAN");
            if (!cfgObj.isEmpty()) {
                CanDecoderConfig cc = m_protocolController->canConfig();
                cc.enabled = true;
                cc.differential = cfgObj.value(QStringLiteral("differential")).toBool(cc.differential);
                cc.chA = cfgObj.value(QStringLiteral("chA")).toInt(cc.chA);
                cc.chB = cfgObj.value(QStringLiteral("chB")).toInt(cc.chB);
                cc.bitrate = cfgObj.value(QStringLiteral("bitrate")).toInt(cc.bitrate);
                cc.samplePointPct = cfgObj.value(QStringLiteral("samplePointPct")).toDouble(cc.samplePointPct);
                cc.thresholdV = cfgObj.value(QStringLiteral("thresholdV")).toDouble(cc.thresholdV);
                cc.hysteresisV = cfgObj.value(QStringLiteral("hysteresisV")).toDouble(cc.hysteresisV);
                cc.invertLogic = cfgObj.value(QStringLiteral("invertLogic")).toBool(cc.invertLogic);
                cc.enableDbc = cfgObj.value(QStringLiteral("enableDbc")).toBool(cc.enableDbc);
                const QString dbcName = cfgObj.value(QStringLiteral("dbcFileName")).toString().trimmed();
                if (!dbcName.isEmpty()) {
                    const QString siblingDbc = QFileInfo(filePath).dir().filePath(dbcName);
                    if (QFileInfo::exists(siblingDbc))
                        cc.dbcFilePath = siblingDbc;
                }
                cc.showBusOverlay = true;
                m_protocolController->setCanConfig(cc, true);
            }
        } else if (decodeBusProp == QLatin1String("arinc429")) {
            targetBus = DecodeBus::Arinc429;
            targetLabel = QStringLiteral("ARINC 429");
            if (!cfgObj.isEmpty()) {
                Arinc429DecoderConfig ac = m_protocolController->arinc429Config();
                ac.enabled = true;
                ac.differential = cfgObj.value(QStringLiteral("differential")).toBool(ac.differential);
                ac.chA = cfgObj.value(QStringLiteral("chA")).toInt(ac.chA);
                ac.chB = cfgObj.value(QStringLiteral("chB")).toInt(ac.chB);
                ac.bitrate = cfgObj.value(QStringLiteral("bitrate")).toInt(ac.bitrate);
                ac.highThreshV = cfgObj.value(QStringLiteral("highThreshV")).toDouble(ac.highThreshV);
                ac.lowThreshV = cfgObj.value(QStringLiteral("lowThreshV")).toDouble(ac.lowThreshV);
                ac.hysteresisV = cfgObj.value(QStringLiteral("hysteresisV")).toDouble(ac.hysteresisV);
                ac.oddParity = cfgObj.value(QStringLiteral("oddParity")).toBool(ac.oddParity);
                ac.decodeEngineeringUnits = cfgObj.value(QStringLiteral("decodeEngineeringUnits")).toBool(ac.decodeEngineeringUnits);
                ac.showBusOverlay = true;
                m_protocolController->setArinc429Config(ac, true);
            }
        } else if (decodeBusProp == QLatin1String("mil1553") || decodeBusProp == QLatin1String("1553b")) {
            targetBus = DecodeBus::Mil1553;
            targetLabel = QStringLiteral("MIL-STD-1553B");
            if (!cfgObj.isEmpty()) {
                Mil1553DecoderConfig mc = m_protocolController->mil1553Config();
                mc.enabled = true;
                mc.differential = cfgObj.value(QStringLiteral("differential")).toBool(mc.differential);
                mc.chA = cfgObj.value(QStringLiteral("chA")).toInt(mc.chA);
                mc.chB = cfgObj.value(QStringLiteral("chB")).toInt(mc.chB);
                mc.bitrate = cfgObj.value(QStringLiteral("bitrate")).toInt(mc.bitrate);
                mc.highThreshV = cfgObj.value(QStringLiteral("highThreshV")).toDouble(mc.highThreshV);
                mc.lowThreshV = cfgObj.value(QStringLiteral("lowThreshV")).toDouble(mc.lowThreshV);
                mc.hysteresisV = cfgObj.value(QStringLiteral("hysteresisV")).toDouble(mc.hysteresisV);
                mc.checkTransactionRules = cfgObj.value(QStringLiteral("checkTransactionRules")).toBool(mc.checkTransactionRules);
                mc.showBusOverlay = true;
                m_protocolController->setMil1553Config(mc, true);
            }
        } else {
            recognized = false;
        }

        if (recognized)
            selectDecodeBus(targetBus, targetLabel);
    }
    if (m_protocolController && m_protocolController->isActiveBusEnabled())
        m_protocolController->scheduleDecode();

    updateAcquisitionControls();
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    updateMeasurements();

    const QString truncNote = tdms.truncated ? QStringLiteral("（仅加载前 1,048,576 点）") : QString();
    statusBar()->showMessage(QStringLiteral("已加载 NI TDMS 回放：%1（%2 路，%3 点/路）%4")
        .arg(filePath).arg(qPopulationCount(chMask)).arg(pointCount).arg(truncNote), 5000);
    return true;
}

bool MainWindow::enterCsvReplayMode(const QString &filePath, QString *errOut)
{
    QString err;
    const CsvReplayData csv = loadCsvWaveform(filePath, &err);
    if (csv.channels.isEmpty()) {
        if (errOut) *errOut = err.isEmpty() ? QStringLiteral("CSV 文件加载失败") : err;
        return false;
    }

    m_recordPanel->closeRecord();
    m_replayBrowser->setCurrentWidget(m_fileReplayPane);
    if (m_channelsDock) m_channelsDock->show();
    m_replayModel->clearAllBuffers();
    m_replayFileTriggerValid = false;
    m_replayFileTrigger = {};
    m_replayParamPanel->setTriggerConfiguration(csv.hasTrigger,
        csv.hasTrigger ? QStringLiteral("触发零点取自 CSV 时间轴") : QString());

    const QSignalBlocker channelsChanged(m_replayTree);
    m_replayTree->clear();
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        auto &cd = m_replayModel->channelWritable(ch);
        cd.enabled = false;
        cd.visible = false;
        cd.alias.clear();
        cd.unit = QStringLiteral("V");
    }

    quint32 chMask = 0;
    int pointCount = 0;
    for (const CsvReplayChannel &src : csv.channels) {
        if (src.channelIndex < 0 || src.channelIndex >= WD_MAX_CH || src.values.isEmpty()) continue;
        const int ch = src.channelIndex;
        chMask |= (1u << ch);
        pointCount = qMax(pointCount, src.values.size());

        double maxAbs = 0.0;
        for (double v : src.values) maxAbs = qMax(maxAbs, std::fabs(v));
        const double nominalRange = qMax(maxAbs * 1.05, 1e-3);
        const double k = VoltageConverter::makeK(nominalRange, 1.0, 0);

        QVector<qint16> raw(src.values.size());
        for (int i = 0; i < src.values.size(); ++i)
            raw[i] = static_cast<qint16>(qBound(-32767.0, std::round(src.values.at(i) / k), 32767.0));

        ChannelData &cd = m_replayModel->channelWritable(ch);
        cd.sampleRate = csv.sampleRate;
        cd.rangeVpp = nominalRange;
        cd.probe = 1.0;
        cd.cardRange = 0;
        cd.unit = src.unit.isEmpty() ? QStringLiteral("V") : src.unit;
        cd.alias = src.alias;
        cd.displayVoltPerDiv = pickNiceVoltPerDiv(maxAbs);
        cd.displayOffsetV = 0.0;
        cd.samples = std::move(raw);
        cd.offlineData = true;
        cd.enabled = true;
        cd.visible = true;

        auto *item = new QTreeWidgetItem(m_replayTree, {cd.displayName(ch)});
        item->setIcon(0, ScopeIcons::colorSwatch(cd.color, 10));
        item->setData(0, Qt::UserRole, ch);
        item->setCheckState(0, Qt::Checked);
    }

    if (!chMask || pointCount <= 0) {
        if (errOut) *errOut = QStringLiteral("CSV 中无可用通道波形");
        return false;
    }

    if (m_fileReplayInfoLabel) {
        m_fileReplayInfoLabel->setText(QStringLiteral("%1 (CSV)\n%2 路 · %3 · %4 点/路")
            .arg(QFileInfo(filePath).fileName())
            .arg(qPopulationCount(chMask))
            .arg(ScopeDsp::formatSiValue(csv.sampleRate, QStringLiteral("Hz"), 4))
            .arg(pointCount));
    }

    if (csv.hasTrigger)
        m_replayModel->setCaptureEndMs(double(pointCount - csv.triggerPoint) * 1000.0 / csv.sampleRate);
    else
        m_replayModel->setCaptureEndMs(0.0);

    m_replayPlotArea->applyChannelMask(chMask);
    for (auto *plot : m_replayPlotArea->widgets()) {
        plot->setTriggerLevelEditable(!csv.hasTrigger);
        plot->setTimeScaleMs(qBound(0.00001, pointCount * 100.0 / csv.sampleRate, 100000.0));
        plot->setTimeOffsetMs(0.0);
    }
    if (auto *plot = m_replayPlotArea->activeWidget())
        plot->setFocusChannel(qCountTrailingZeroBits(chMask));

    m_replayModel->notifyDataArrived(chMask, 0, quint64(pointCount));
    m_stack->setCurrentWidget(m_replayPage);
    updateAcquisitionControls();
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    updateMeasurements();
    const QString truncNote = csv.truncated ? QStringLiteral("（仅加载前 1,048,576 点）") : QString();
    statusBar()->showMessage(QStringLiteral("已加载 CSV 回放：%1（%2 路，%3 点/路）%4")
        .arg(filePath).arg(qPopulationCount(chMask)).arg(pointCount).arg(truncNote), 5000);
    return true;
}

bool MainWindow::enterRawReplayMode(const QString &filePath, QString *errOut)
{
    QString err;
    const RawReplayData raw = loadRawWaveform(filePath, &err);
    if (!raw.channelMask || raw.pointCount == 0) {
        if (errOut) *errOut = err.isEmpty() ? QStringLiteral("原始数据加载失败") : err;
        return false;
    }

    m_recordPanel->closeRecord();
    m_replayBrowser->setCurrentWidget(m_fileReplayPane);
    if (m_channelsDock) m_channelsDock->show();
    m_replayModel->clearAllBuffers();
    m_replayFileTriggerValid = false;
    m_replayFileTrigger = {};
    m_replayParamPanel->setTriggerConfiguration(false, QString());

    const QSignalBlocker channelsChanged(m_replayTree);
    m_replayTree->clear();
    std::array<QString, 32> rawDirNames{};
    readSmbDirectoryChannelNames(QFileInfo(filePath).absolutePath(), rawDirNames);
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        auto &cd = m_replayModel->channelWritable(ch);
        cd.alias = rawDirNames[size_t(ch)];
        cd.unit = QStringLiteral("V");
        if (raw.channelMask & (1u << ch)) {
            cd.sampleRate = raw.sampleRate;
            cd.rangeVpp = raw.rangeVpp[ch] > 0.0 ? raw.rangeVpp[ch] : 5.0;
            cd.probe = 1.0;
            cd.cardRange = raw.cardRange;
            cd.samples = raw.channels.at(ch);
            cd.offlineData = true;
            cd.enabled = cd.visible = true;
            auto *item = new QTreeWidgetItem(m_replayTree, {cd.displayName(ch)});
            item->setIcon(0, ScopeIcons::colorSwatch(cd.color, 10));
            item->setData(0, Qt::UserRole, ch);
            item->setCheckState(0, Qt::Checked);
        } else {
            cd.enabled = cd.visible = false;
        }
    }

    if (m_fileReplayInfoLabel) {
        m_fileReplayInfoLabel->setText(QStringLiteral("%1 (RAW)\n%2 路 · %3 · %4 点/路")
            .arg(QFileInfo(filePath).fileName())
            .arg(qPopulationCount(raw.channelMask))
            .arg(ScopeDsp::formatSiValue(raw.sampleRate, QStringLiteral("Hz"), 4))
            .arg(raw.pointCount));
    }

    m_replayModel->setCaptureEndMs(0.0);
    m_replayPlotArea->applyChannelMask(raw.channelMask);
    for (auto *plot : m_replayPlotArea->widgets()) {
        plot->setTriggerLevelEditable(true);
        plot->setTimeScaleMs(qBound(0.00001, raw.pointCount * 100.0 / raw.sampleRate, 100000.0));
        plot->setTimeOffsetMs(0.0);
    }
    if (auto *plot = m_replayPlotArea->activeWidget())
        plot->setFocusChannel(qCountTrailingZeroBits(raw.channelMask));

    m_replayModel->notifyDataArrived(raw.channelMask, 0, raw.pointCount);
    m_stack->setCurrentWidget(m_replayPage);
    updateAcquisitionControls();
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    updateMeasurements();
    const QString truncNote = raw.truncated ? QStringLiteral("（仅加载前 1,048,576 点）") : QString();
    statusBar()->showMessage(QStringLiteral("已加载 RAW 回放：%1（%2 路，%3 点/路）%4")
        .arg(filePath).arg(qPopulationCount(raw.channelMask)).arg(raw.pointCount).arg(truncNote), 5000);
    return true;
}

bool MainWindow::enterSegmentReplayMode(const QString &filePath, QString *errOut)
{
    const StandaloneSegmentData seg = readStandaloneSegmentFile(filePath);
    if (!seg.error.isEmpty() || !seg.channelMask || seg.pointCount == 0) {
        if (errOut) *errOut = seg.error.isEmpty() ? QStringLiteral("分段文件无有效样点") : seg.error;
        return false;
    }

    m_recordPanel->closeRecord();
    m_replayBrowser->setCurrentWidget(m_fileReplayPane);
    if (m_channelsDock) m_channelsDock->show();
    m_replayModel->clearAllBuffers();
    m_replayFileTriggerValid = false;
    m_replayFileTrigger = {};
    m_replayParamPanel->setTriggerConfiguration(false, QStringLiteral("无 record.json，按默认 ±5 V 量程显示"));

    const QSignalBlocker channelsChanged(m_replayTree);
    m_replayTree->clear();
    std::array<QString, 32> segDirNames{};
    const QString segDir = QFileInfo(filePath).absolutePath();
    if (!readSmbDirectoryChannelNames(segDir, segDirNames))
        readSmbDirectoryChannelNames(QDir(segDir).filePath(QStringLiteral("..")), segDirNames);
    for (int ch = 0; ch < WD_MAX_CH; ++ch) {
        auto &cd = m_replayModel->channelWritable(ch);
        cd.alias = segDirNames[size_t(ch)];
        cd.unit = QStringLiteral("V");
        if (seg.channelMask & (1u << ch)) {
            cd.sampleRate = seg.sampleRate;
            cd.rangeVpp = 5.0;
            cd.probe = 1.0;
            cd.cardRange = 0;
            cd.samples = seg.channels.at(ch);
            cd.offlineData = true;
            cd.enabled = cd.visible = true;
            auto *item = new QTreeWidgetItem(m_replayTree, {cd.displayName(ch)});
            item->setIcon(0, ScopeIcons::colorSwatch(cd.color, 10));
            item->setData(0, Qt::UserRole, ch);
            item->setCheckState(0, Qt::Checked);
        } else {
            cd.enabled = cd.visible = false;
        }
    }

    if (m_fileReplayInfoLabel) {
        m_fileReplayInfoLabel->setText(QStringLiteral("%1 (分段 BIN)\n%2 路 · %3 · %4 点/路")
            .arg(QFileInfo(filePath).fileName())
            .arg(qPopulationCount(seg.channelMask))
            .arg(ScopeDsp::formatSiValue(seg.sampleRate, QStringLiteral("Hz"), 4))
            .arg(seg.pointCount));
    }

    m_replayModel->setCaptureEndMs(0.0);
    m_replayPlotArea->applyChannelMask(seg.channelMask);
    for (auto *plot : m_replayPlotArea->widgets()) {
        plot->setTriggerLevelEditable(true);
        plot->setTimeScaleMs(qBound(0.00001, seg.pointCount * 100.0 / seg.sampleRate, 100000.0));
        plot->setTimeOffsetMs(0.0);
    }
    if (auto *plot = m_replayPlotArea->activeWidget())
        plot->setFocusChannel(qCountTrailingZeroBits(seg.channelMask));

    m_replayModel->notifyDataArrived(seg.channelMask, 0, seg.pointCount);
    m_stack->setCurrentWidget(m_replayPage);
    updateAcquisitionControls();
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    updateMeasurements();
    const QString truncNote = seg.truncated ? QStringLiteral("（仅加载前 1,048,576 点）") : QString();
    statusBar()->showMessage(QStringLiteral("已加载分段文件：%1（%2 路，%3 点/路）%4")
        .arg(filePath).arg(qPopulationCount(seg.channelMask)).arg(seg.pointCount).arg(truncNote), 5000);
    return true;
}

bool MainWindow::exportHtmlReportToFile(const QString &filePath, QString *errOut)
{
    WaveformModel *model = currentModel();
    WaveformWidget *plot = activePlot();
    if (!model || !plot) {
        if (errOut) *errOut = QStringLiteral("当前无活动示波画布");
        return false;
    }

    TestReportInput rep;
    rep.editionName = isLocalEdition()
        ? QStringLiteral("本机 PCIe 直连版 (ScopeLocal)")
        : QStringLiteral("千兆网络分布式版 (ScopeNetwork)");

    const bool live = (!m_stack || m_stack->currentWidget() == m_livePage);
    if (live) {
        if (isLocalEdition()) {
            rep.deviceSummary = QStringLiteral("本机 PCIe 总线 (%1)")
                .arg(connectedBoardId() == FRAME_BOARD_ID_WD7104 ? QStringLiteral("WD7104 高速 4 路")
                                                                 : QStringLiteral("WD6522 低速 32 路"));
        } else {
            rep.deviceSummary = QStringLiteral("%1:%2 (%3)")
                .arg(m_deviceAddress).arg(m_devicePort)
                .arg(connectedBoardId() == FRAME_BOARD_ID_WD7104 ? QStringLiteral("WD7104")
                                                                 : QStringLiteral("WD6522"));
        }
    } else if (m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel && plot->replayRecord()) {
        rep.deviceSummary = QStringLiteral("存储记录回放 #%1").arg(plot->replayRecord()->info.recordId);
    } else {
        rep.deviceSummary = QStringLiteral("离线标准文件回放");
    }

    QList<int> chs = (plot->replayRecord() != nullptr)
        ? plot->selectedChannels()
        : displayedChannelsForPlot(model, plot);
    if (chs.isEmpty()) chs = model->enabledChannels();

    double primaryRate = 0.0;
    if (plot->replayRecord() && plot->replayRecord()->info.sampleRate > 0) {
        primaryRate = double(plot->replayRecord()->info.sampleRate);
    } else if (!chs.isEmpty()) {
        const int c0 = chs.first();
        primaryRate = model->completedCapture().received && model->completedCapture().sampleRate > 0
            ? double(model->completedCapture().sampleRate)
            : model->channel(c0).sampleRate;
    }
    if (primaryRate <= 0.0 && live)
        primaryRate = selectedSampleRateHz();
    rep.sampleRateText = (primaryRate > 0.0)
        ? SiUnitParser::formatSiAuto(primaryRate, 1.0, QStringLiteral("Sa/s"), QString(), 4)
        : QStringLiteral("--");

    rep.timebaseText = SiUnitParser::formatSiAuto(
        plot->timeScaleMs(), 1e-3, QStringLiteral("s"), QStringLiteral("/div"), 3);

    if (model->trigMode() == TrigMode::Software) {
        rep.triggerSummary = QStringLiteral("软件自由触发");
    } else {
        const QString modeName = (model->trigMode() == TrigMode::PulseWidth)
            ? QStringLiteral("脉宽触发") : QStringLiteral("边沿触发");
        const QString edgeName = (model->trigEdge() == TrigEdge::Falling)
            ? QStringLiteral("下降沿 ↓") : QStringLiteral("上升沿 ↑");
        rep.triggerSummary = QStringLiteral("%1 · CH%2 · %3 · %4")
            .arg(modeName)
            .arg(model->trigSource())
            .arg(edgeName)
            .arg(SiUnitParser::formatSiAuto(model->trigLevel(), 1.0, QStringLiteral("V"), QString(), 3));
    }

    rep.screenshot = renderWaveformScreenshot();

    for (int ch : chs) {
        if (ch < 0 || ch >= model->numChannels()) continue;
        const ChannelData &cd = model->channel(ch);
        const QString unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
        const double vdiv = plot->effectiveVerticalScale(ch);
        const double voff = plot->effectiveVerticalOffset(ch);

        TestReportChannelRow crow;
        crow.channelLabel = cd.displayName(ch);
        crow.colorHex = cd.color.name();
        crow.scalePerDiv = SiUnitParser::formatSiAuto(vdiv, 1.0, unit, QStringLiteral("/div"), 3);
        crow.offsetText = SiUnitParser::formatSiAuto(voff, 1.0, unit, QString(), 3);
        crow.coupling = (cd.coupling == CouplingMode::AC) ? QStringLiteral("AC")
                      : (cd.coupling == CouplingMode::GND) ? QStringLiteral("GND")
                      : QStringLiteral("DC");
        if (cd.imp50Ohm) crow.coupling += QStringLiteral(" · 50Ω");
        crow.probe = QStringLiteral("%1×").arg(cd.probe > 0.0 ? cd.probe : 1.0, 0, 'g', 4);
        crow.bandwidth = (cd.bwLimitHz > 0)
            ? ScopeDsp::formatSiValue(double(cd.bwLimitHz), QStringLiteral("Hz"), 3)
            : QStringLiteral("全带宽");
        rep.channels.append(crow);

        const Measurement m = measureSamplesForChannel(ch, model);
        TestReportMeasureRow mrow;
        mrow.channelLabel = crow.channelLabel;
        mrow.colorHex = crow.colorHex;
        mrow.unit = unit;
        mrow.result = m.result;
        rep.measurements.append(mrow);
    }

    const WaveformWidget::MaskTestStats ms = plot->maskTestStats();
    rep.mask.enabled = ms.enabled;
    rep.mask.sourceChannel = QStringLiteral("CH%1").arg(ms.sourceChannel);
    rep.mask.toleranceText = QStringLiteral("±%1 div (X) × ±%2 div (Y)")
        .arg(ms.tolXDiv, 0, 'g', 3).arg(ms.tolYDiv, 0, 'g', 3);
    rep.mask.testedFrames = ms.testedFrames;
    rep.mask.failedFrames = ms.failedFrames;
    rep.mask.failedPoints = ms.failedPoints;

    if (m_eyeDock && !m_eyeDock->isHidden() && m_eyePanel && m_eyePanel->hasValidResult()) {
        const EyeDiagramConfig ec = m_eyePanel->config();
        const EyeDiagramResult &er = m_eyePanel->lastResult();
        rep.eye.active = true;
        rep.eye.sourceLabel = ec.differential
            ? QStringLiteral("CH%1 − CH%2").arg(ec.sourceChannel).arg(ec.diffNegChannel)
            : QStringLiteral("CH%1").arg(ec.sourceChannel);
        rep.eye.eyeHeightText = SiUnitParser::formatSiAuto(er.eyeHeightV, 1.0, QStringLiteral("V"), QString(), 4);
        rep.eye.eyeWidthText = QStringLiteral("%1 UI (%2)")
            .arg(er.eyeWidthUi, 0, 'f', 3)
            .arg(SiUnitParser::formatSiAuto(er.eyeWidthSec, 1.0, QStringLiteral("s"), QString(), 4));
        rep.eye.jitterText = QStringLiteral("%1 / %2")
            .arg(SiUnitParser::formatSiAuto(er.jitterPkPkSec, 1.0, QStringLiteral("s"), QString(), 4),
                 SiUnitParser::formatSiAuto(er.jitterRmsSec, 1.0, QStringLiteral("s"), QString(), 4));
        rep.eye.crossingText = QStringLiteral("%1%").arg(er.crossingPct, 0, 'f', 1);
        rep.eye.qFactorText = QString::number(er.qFactor, 'g', 4);
        rep.eye.snrText = QStringLiteral("%1 dB").arg(er.snrDb, 0, 'f', 1);
        rep.eye.bitRateText = SiUnitParser::formatSiAuto(er.recoveredBitRateHz, 1.0, QStringLiteral("Hz"), QString(), 4);
        rep.eye.totalTraces = er.totalTraces;
        rep.eye.maskEnabled = er.maskEnabled;
        rep.eye.maskPass = er.maskPass;
        rep.eye.maskViolations = er.maskViolations;
    }

    if (m_protocolDock && !m_protocolDock->isHidden() && m_protocolController) {
        ProtocolPanel *pp = currentProtocolPanel();
        QAbstractItemModel *tm = (pp && pp->tableView()) ? pp->tableView()->model() : nullptr;
        if (tm && tm->rowCount() > 0) {
            rep.protocol.active = true;
            switch (m_protocolController->activeBus()) {
            case ProtocolBusKind::Spi:      rep.protocol.busName = QStringLiteral("SPI"); break;
            case ProtocolBusKind::I2c:      rep.protocol.busName = QStringLiteral("I²C"); break;
            case ProtocolBusKind::Can:      rep.protocol.busName = QStringLiteral("CAN"); break;
            case ProtocolBusKind::Arinc429: rep.protocol.busName = QStringLiteral("ARINC 429"); break;
            case ProtocolBusKind::Mil1553:  rep.protocol.busName = QStringLiteral("MIL-STD-1553B"); break;
            case ProtocolBusKind::Serial:
            default:                        rep.protocol.busName = QStringLiteral("UART / Modbus"); break;
            }
            const int rows = tm->rowCount();
            const int cols = tm->columnCount();
            rep.protocol.totalFrames = quint64(rows);
            quint64 errCnt = 0;
            const int previewCap = qMin(rows, 12);
            for (int r = 0; r < qMin(rows, 2000); ++r) {
                QStringList fields;
                bool rowErr = false;
                for (int c = 0; c < cols; ++c) {
                    const QString cell = tm->data(tm->index(r, c), Qt::DisplayRole).toString().trimmed();
                    if (!cell.isEmpty()) fields << cell;
                    if (cell.contains(QStringLiteral("错误")) || cell.contains(QStringLiteral("ERR")) ||
                        cell.contains(QStringLiteral("CRC")) || cell.contains(QStringLiteral("NACK")) ||
                        cell.contains(QStringLiteral("奇偶"))) {
                        if (c == cols - 1 || cell.contains(QStringLiteral("错误")) || cell.contains(QStringLiteral("ERR")))
                            rowErr = true;
                    }
                }
                if (rowErr) ++errCnt;
                if (r < previewCap && !fields.isEmpty())
                    rep.protocol.sampleFrameLines << fields.join(QStringLiteral("  |  "));
            }
            rep.protocol.errorFrames = errCnt;
        }
    }

    return TestReportExporter::writeHtmlToFile(filePath, rep, errOut);
}

void MainWindow::exportTestReport()
{
    const QString defaultName = QStringLiteral("scope_report_%1.html")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss")));
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("生成工程测试报告"),
        defaultName,
        QStringLiteral("HTML5 测试报告 (*.html)"));
    if (path.isEmpty()) return;

    QString err;
    if (!exportHtmlReportToFile(path, &err)) {
        QMessageBox::warning(this, QStringLiteral("生成报告失败"),
                             err.isEmpty() ? QStringLiteral("无法写入测试报告文件") : err);
        return;
    }
    statusBar()->showMessage(QStringLiteral("已生成测试报告（可直接浏览器打开或打印 PDF）：%1").arg(path), 6000);
    ScopeToast::showToast(this,
                          QStringLiteral("已生成 HTML5 测试报告：%1").arg(QFileInfo(path).fileName()),
                          ScopeToast::Level::Success, 3500);
}
