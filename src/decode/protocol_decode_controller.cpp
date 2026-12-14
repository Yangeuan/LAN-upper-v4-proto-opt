#include "protocol_decode_controller.h"

#include "plotarea.h"
#include "protocol_dock_widget.h"
#include "protocol_panel.h"
#include "scope_dsp.h"
#include "scope_thread_pools.h"
#include "smb_protocol_engine.h"
#include "voltageconverter.h"
#include "wave_data_view.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

#include <QPointer>
#include <QStringList>
#include <QVariant>
#include <QtConcurrentRun>
#include <cmath>

namespace {

bool fuzzyEq(double a, double b)
{
    return std::fabs(a - b) <= 1e-12 * qMax(1.0, qMax(std::fabs(a), std::fabs(b)));
}

QVector<quint32> parseHexTokens(QString raw)
{
    QVector<quint32> out;
    raw = raw.trimmed();
    if (raw.isEmpty()) return out;
    raw.replace(QLatin1Char(','), QLatin1Char(' '));
    raw.replace(QLatin1Char(';'), QLatin1Char(' '));
    const QStringList parts = raw.split(QLatin1Char(' '), QString::SkipEmptyParts);
    for (QString tok : parts) {
        if (tok.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
            tok = tok.mid(2);
        bool ok = false;
        const quint32 v = tok.toUInt(&ok, 16);
        if (ok) out.append(v);
    }
    return out;
}

std::array<double, 4> recordChannelFingerprintsByChannels(const WaveformModel *model,
                                                          const SmbReplayRecording *rec,
                                                          const int chs[4])
{
    std::array<double, 4> out{};
    if (!model || !rec) return out;
    for (int i = 0; i < 4; ++i) {
        const int ch = chs[i];
        if (ch < 0 || ch >= model->numChannels()) continue;
        const auto &cd = model->channel(ch);
        if (cd.coupling == CouplingMode::GND) {
            out[i] = 0.0;
        } else {
            out[i] = rec->info.channelScaleVPerLsb(ch) * (cd.probe > 0 ? cd.probe : 1.0) * (cd.inverted ? -1.0 : 1.0);
        }
    }
    return out;
}

std::array<double, 4> recordChannelFingerprints(const WaveformModel *model,
                                                const SmbReplayRecording *rec,
                                                const SerialDecoderConfig &cfg)
{
    const int chs[4] = {cfg.chA, cfg.chB, cfg.rxChA, cfg.rxChB};
    return recordChannelFingerprintsByChannels(model, rec, chs);
}

std::array<double, 4> recordSpiChannelFingerprints(const WaveformModel *model,
                                                   const SmbReplayRecording *rec,
                                                   const SpiDecoderConfig &cfg)
{
    const int chs[4] = {cfg.sclkCh, cfg.mosiCh, cfg.misoCh, cfg.csCh};
    return recordChannelFingerprintsByChannels(model, rec, chs);
}

std::array<double, 4> modelChannelFingerprintsByChannels(const WaveformModel *model,
                                                         const int chs[4])
{
    std::array<double, 4> out{};
    if (!model) return out;
    const auto &completed = model->completedCapture();
    for (int i = 0; i < 4; ++i) {
        const int ch = chs[i];
        if (ch < 0 || ch >= model->numChannels()) continue;
        const auto &cd = model->channel(ch);
        ChannelConditionParams cp = cd.conditionParams(cd.hwAcCoupled);
        if (completed.received) {
            cp.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
            cp.cardRange = completed.cardRange;
            cp.hardwareAcApplied = (completed.hwAcMask & (1u << ch)) != 0;
        }
        const double eff = (cp.coupling == CouplingMode::GND) ? 0.0 : ScopeDsp::effectiveScale(cp);
        out[i] = eff + cp.offsetV * 1e-3 + int(cp.coupling) * 1e3 + double(cp.bwLimitHz) * 1e-6;
    }
    return out;
}

std::array<double, 4> modelChannelFingerprints(const WaveformModel *model,
                                               const SerialDecoderConfig &cfg)
{
    const int chs[4] = {cfg.chA, cfg.chB, cfg.rxChA, cfg.rxChB};
    return modelChannelFingerprintsByChannels(model, chs);
}

std::array<double, 4> modelSpiChannelFingerprints(const WaveformModel *model,
                                                  const SpiDecoderConfig &cfg)
{
    const int chs[4] = {cfg.sclkCh, cfg.mosiCh, cfg.misoCh, cfg.csCh};
    return modelChannelFingerprintsByChannels(model, chs);
}

SerialDecoder::RawChannelInput makeRawChannelInput(const WaveformModel *model,
                                                   int ch,
                                                   int limitPts,
                                                   bool hasCompleted,
                                                   double rate)
{
    SerialDecoder::RawChannelInput in;
    const auto &cd = model->channelInfo(ch);
    in.samples = cd.samples; // O(1) 隐式共享，绝不在 GUI 线程 mid() 深拷贝
    in.sampleCount = qMin(cd.samples.size(), limitPts);
    if (hasCompleted) {
        const auto &completed = model->completedCapture();
        in.cparams = cd.conditionParams((completed.hwAcMask & (1u << ch)) != 0, rate);
        in.cparams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
        in.cparams.cardRange = completed.cardRange;
    } else {
        in.cparams = cd.conditionParams(cd.hwAcCoupled, rate);
    }
    return in;
}

bool extractContiguousChannelFallback(const WaveformModel *model,
                                      int chA,
                                      bool differential,
                                      int chB,
                                      QVector<double> &outSig,
                                      double *outRate)
{
    if (!model || !outRate) return false;
    if (chA < 0 || chA >= model->numChannels()) return false;
    const auto &cdA = model->channelInfo(chA);
    const auto &completed = model->completedCapture();
    const bool hasCompleted = completed.received > 0 && completed.sampleRate > 0;
    const double rate = hasCompleted ? completed.sampleRate : cdA.sampleRate;
    if (rate <= 0.0 || cdA.samples.isEmpty()) return false;
    if (hasCompleted && !(completed.mask & (1u << chA))) return false;
    int total = hasCompleted ? qMin(cdA.samples.size(), completed.points) : cdA.samples.size();
    if (differential) {
        if (chB < 0 || chB >= model->numChannels()) return false;
        const auto &cdB = model->channelInfo(chB);
        if (hasCompleted && !(completed.mask & (1u << chB))) return false;
        if (cdB.samples.isEmpty()) return false;
        total = qMin(total, cdB.samples.size());
    }
    if (total < 64) return false;

    constexpr int kWindow = 262144;
    int lo = 0;
    if (total > kWindow) {
        const qint16 *pA = cdA.samples.constData();
        const qint16 *pB = differential ? model->channelInfo(chB).samples.constData() : nullptr;
        const qint64 refDiff = pB ? (qint64(pA[0]) - qint64(pB[0])) : qint64(pA[0]);
        qint64 maxAbsDev = 0;
        const int step = qMax(1, total / 8192);
        for (int i = 0; i < total; i += step) {
            const qint64 d = std::abs((pB ? (qint64(pA[i]) - qint64(pB[i])) : qint64(pA[i])) - refDiff);
            if (d > maxAbsDev) maxAbsDev = d;
        }
        const qint64 trigDelta = qMax<qint64>(32, maxAbsDev / 4);
        int firstActive = -1;
        for (int i = 0; i < total; i += step) {
            const qint64 d = std::abs((pB ? (qint64(pA[i]) - qint64(pB[i])) : qint64(pA[i])) - refDiff);
            if (d >= trigDelta) { firstActive = i; break; }
        }
        if (firstActive >= 0)
            lo = qBound(0, firstActive - kWindow / 8, total - kWindow);
    }

    const int cnt = qMin(kWindow, total - lo);
    auto cond = [&](int ch) {
        const auto &cd = model->channelInfo(ch);
        ChannelConditionParams cp = hasCompleted
            ? cd.conditionParams((completed.hwAcMask & (1u << ch)) != 0, rate)
            : cd.conditionParams(cd.hwAcCoupled, rate);
        if (hasCompleted) {
            cp.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
            cp.cardRange = completed.cardRange;
        }
        return ScopeDsp::conditionSamples(cd.samples.constData() + lo, cnt, cp);
    };
    outSig = cond(chA);
    if (differential) {
        const QVector<double> sigB = cond(chB);
        if (sigB.size() == outSig.size()) {
            for (int i = 0; i < outSig.size(); ++i)
                outSig[i] -= sigB.at(i);
        }
    }
    *outRate = rate;
    return outSig.size() >= 64;
}

bool extractContiguousFallbackSignal(const WaveformModel *model,
                                     const SerialDecoderConfig &cfg,
                                     QVector<double> &outSig,
                                     double *outRate)
{
    return extractContiguousChannelFallback(model, cfg.chA, cfg.differential, cfg.chB, outSig, outRate);
}

bool extractSpiChannelSignal(const WaveformModel *model,
                             const WaveformWidget *plot,
                             int ch,
                             QVector<double> &outSig)
{
    if (!model || !plot || ch < 0 || ch >= model->numChannels())
        return false;
    const WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(model, plot, QList<int>{ch}, 64, 262144, true);
    if (ext.ok) {
        outSig = ext.channels.value(ch);
        if (outSig.size() >= 64)
            return true;
    }
    double fallbackRate = 0.0;
    return extractContiguousChannelFallback(model, ch, false, -1, outSig, &fallbackRate);
}

} // namespace

bool ProtocolDecodeController::DecodeParamKey::operator==(const DecodeParamKey &o) const
{
    return protocol == o.protocol &&
           differential == o.differential &&
           chA == o.chA &&
           chB == o.chB &&
           enableRx == o.enableRx &&
           rxChA == o.rxChA &&
           rxChB == o.rxChB &&
           baudRate == o.baudRate &&
           dataBits == o.dataBits &&
           parity == o.parity &&
           fuzzyEq(stopBits, o.stopBits) &&
           bitOrder == o.bitOrder &&
           fuzzyEq(thresholdV, o.thresholdV) &&
           fuzzyEq(hysteresisV, o.hysteresisV) &&
           invertLogic == o.invertLogic &&
           fuzzyEq(packetGapChars, o.packetGapChars) &&
           decodeModbusRtu == o.decodeModbusRtu;
}

ProtocolDecodeController::DecodeParamKey
ProtocolDecodeController::DecodeParamKey::fromConfig(const SerialDecoderConfig &cfg)
{
    DecodeParamKey k;
    k.protocol = int(cfg.protocol);
    k.differential = cfg.differential;
    k.chA = cfg.chA;
    k.chB = cfg.chB;
    k.enableRx = cfg.enableRx;
    k.rxChA = cfg.rxChA;
    k.rxChB = cfg.rxChB;
    k.baudRate = cfg.baudRate;
    k.dataBits = cfg.dataBits;
    k.parity = int(cfg.parity);
    k.stopBits = cfg.stopBits;
    k.bitOrder = int(cfg.bitOrder);
    k.thresholdV = cfg.thresholdV;
    k.hysteresisV = cfg.hysteresisV;
    k.invertLogic = cfg.invertLogic;
    k.packetGapChars = cfg.packetGapChars;
    k.decodeModbusRtu = cfg.decodeModbusRtu;
    return k;
}

bool ProtocolDecodeController::DisplayOverlayKey::operator==(const DisplayOverlayKey &o) const
{
    return protocol == o.protocol &&
           enabled == o.enabled &&
           differential == o.differential &&
           chA == o.chA &&
           chB == o.chB &&
           enableRx == o.enableRx &&
           rxChA == o.rxChA &&
           rxChB == o.rxChB &&
           fuzzyEq(thresholdV, o.thresholdV) &&
           fuzzyEq(hysteresisV, o.hysteresisV) &&
           radix == o.radix &&
           decodeModbusRtu == o.decodeModbusRtu &&
           showBusOverlay == o.showBusOverlay &&
           showDiffTrace == o.showDiffTrace &&
           showThresholdLine == o.showThresholdLine;
}

ProtocolDecodeController::DisplayOverlayKey
ProtocolDecodeController::DisplayOverlayKey::fromConfig(const SerialDecoderConfig &cfg)
{
    DisplayOverlayKey k;
    k.protocol = int(cfg.protocol);
    k.enabled = cfg.enabled;
    k.differential = cfg.differential;
    k.chA = cfg.chA;
    k.chB = cfg.chB;
    k.enableRx = cfg.enableRx;
    k.rxChA = cfg.rxChA;
    k.rxChB = cfg.rxChB;
    k.thresholdV = cfg.thresholdV;
    k.hysteresisV = cfg.hysteresisV;
    k.radix = int(cfg.radix);
    k.decodeModbusRtu = cfg.decodeModbusRtu;
    k.showBusOverlay = cfg.showBusOverlay;
    k.showDiffTrace = cfg.showDiffTrace;
    k.showThresholdLine = cfg.showThresholdLine;
    return k;
}

bool ProtocolDecodeController::SpiDecodeParamKey::operator==(const SpiDecodeParamKey &o) const
{
    return sclkCh == o.sclkCh &&
           mosiCh == o.mosiCh &&
           misoCh == o.misoCh &&
           csCh == o.csCh &&
           cpol == o.cpol &&
           cpha == o.cpha &&
           wordBits == o.wordBits &&
           bitOrder == o.bitOrder &&
           csActiveLow == o.csActiveLow &&
           fuzzyEq(idleTimeoutUs, o.idleTimeoutUs) &&
           fuzzyEq(thresholdV, o.thresholdV) &&
           fuzzyEq(hysteresisV, o.hysteresisV) &&
           perChannelThreshold == o.perChannelThreshold &&
           fuzzyEq(sclkThreshV, o.sclkThreshV) &&
           fuzzyEq(mosiThreshV, o.mosiThreshV) &&
           fuzzyEq(misoThreshV, o.misoThreshV) &&
           fuzzyEq(csThreshV, o.csThreshV);
}

ProtocolDecodeController::SpiDecodeParamKey
ProtocolDecodeController::SpiDecodeParamKey::fromConfig(const SpiDecoderConfig &cfg)
{
    SpiDecodeParamKey k;
    k.sclkCh = cfg.sclkCh;
    k.mosiCh = cfg.mosiCh;
    k.misoCh = cfg.misoCh;
    k.csCh = cfg.csCh;
    k.cpol = cfg.cpol;
    k.cpha = cfg.cpha;
    k.wordBits = cfg.wordBits;
    k.bitOrder = int(cfg.bitOrder);
    k.csActiveLow = cfg.csActiveLow;
    k.idleTimeoutUs = cfg.idleTimeoutUs;
    k.thresholdV = cfg.thresholdV;
    k.hysteresisV = cfg.hysteresisV;
    k.perChannelThreshold = cfg.perChannelThreshold;
    k.sclkThreshV = cfg.effectiveSclkThresh();
    k.mosiThreshV = cfg.effectiveMosiThresh();
    k.misoThreshV = cfg.effectiveMisoThresh();
    k.csThreshV = cfg.effectiveCsThresh();
    return k;
}

bool ProtocolDecodeController::SpiDisplayOverlayKey::operator==(const SpiDisplayOverlayKey &o) const
{
    return enabled == o.enabled &&
           sclkCh == o.sclkCh &&
           mosiCh == o.mosiCh &&
           misoCh == o.misoCh &&
           csCh == o.csCh &&
           csActiveLow == o.csActiveLow &&
           fuzzyEq(thresholdV, o.thresholdV) &&
           fuzzyEq(hysteresisV, o.hysteresisV) &&
           perChannelThreshold == o.perChannelThreshold &&
           fuzzyEq(sclkThreshV, o.sclkThreshV) &&
           fuzzyEq(mosiThreshV, o.mosiThreshV) &&
           fuzzyEq(misoThreshV, o.misoThreshV) &&
           fuzzyEq(csThreshV, o.csThreshV) &&
           wordBits == o.wordBits &&
           radix == o.radix &&
           showBusOverlay == o.showBusOverlay &&
           showThresholdLine == o.showThresholdLine;
}

ProtocolDecodeController::SpiDisplayOverlayKey
ProtocolDecodeController::SpiDisplayOverlayKey::fromConfig(const SpiDecoderConfig &cfg)
{
    SpiDisplayOverlayKey k;
    k.enabled = cfg.enabled;
    k.sclkCh = cfg.sclkCh;
    k.mosiCh = cfg.mosiCh;
    k.misoCh = cfg.misoCh;
    k.csCh = cfg.csCh;
    k.csActiveLow = cfg.csActiveLow;
    k.thresholdV = cfg.thresholdV;
    k.hysteresisV = cfg.hysteresisV;
    k.perChannelThreshold = cfg.perChannelThreshold;
    k.sclkThreshV = cfg.effectiveSclkThresh();
    k.mosiThreshV = cfg.effectiveMosiThresh();
    k.misoThreshV = cfg.effectiveMisoThresh();
    k.csThreshV = cfg.effectiveCsThresh();
    k.wordBits = cfg.wordBits;
    k.radix = int(cfg.radix);
    k.showBusOverlay = cfg.showBusOverlay;
    k.showThresholdLine = cfg.showThresholdLine;
    return k;
}

ProtocolDecodeController::ProtocolDecodeController(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<SerialDecoderConfig>("SerialDecoderConfig");
    qRegisterMetaType<SerialDecodeResult>("SerialDecodeResult");
    qRegisterMetaType<ProtocolBusKind>("ProtocolBusKind");
    qRegisterMetaType<SpiDecoderConfig>("SpiDecoderConfig");
    qRegisterMetaType<SpiDecodeResult>("SpiDecodeResult");
    qRegisterMetaType<I2cDecoderConfig>("I2cDecoderConfig");
    qRegisterMetaType<CanDecoderConfig>("CanDecoderConfig");
    qRegisterMetaType<Arinc429DecoderConfig>("Arinc429DecoderConfig");
    qRegisterMetaType<Mil1553DecoderConfig>("Mil1553DecoderConfig");
    qRegisterMetaType<BusDecodeResult>("BusDecodeResult");

    m_debounceTimer.setSingleShot(true);
    m_debounceTimer.setInterval(40);
    connect(&m_debounceTimer, &QTimer::timeout, this, &ProtocolDecodeController::runWindowDecode);

    connect(&m_windowWatcher, &QFutureWatcher<SerialDecodeResult>::finished, this, [this]() {
        m_windowInFlight = false;
        const quint64 rev = m_windowWatcher.property("rev").toULongLong();
        const bool forLive = m_windowWatcher.property("live").toBool();
        const SerialDecoderConfig cfg = m_windowWatcher.property("cfg").value<SerialDecoderConfig>();
        const SerialDecodeResult res = m_windowWatcher.result();

        const int side = forLive ? 0 : 1;
        WindowCacheEntry cacheEntry;
        cacheEntry.valid = res.valid;
        cacheEntry.modelPtr = reinterpret_cast<const WaveformModel *>(m_windowWatcher.property("modelPtr").toULongLong());
        cacheEntry.dataVersion = m_windowWatcher.property("dataVersion").toULongLong();
        cacheEntry.fullStaticBuffer = m_windowWatcher.property("fullStatic").toBool();
        cacheEntry.isRecordReplay = m_windowWatcher.property("isRecordReplay").toBool();
        cacheEntry.recPtr = reinterpret_cast<const SmbReplayRecording *>(m_windowWatcher.property("recPtr").toULongLong());
        cacheEntry.firstPoint = m_windowWatcher.property("firstPoint").toULongLong();
        cacheEntry.endPoint = m_windowWatcher.property("endPoint").toULongLong();
        cacheEntry.baseTimeMs = m_windowWatcher.property("baseTimeMs").toDouble();
        cacheEntry.sampleRate = m_windowWatcher.property("sampleRate").toDouble();
        cacheEntry.paramKey = DecodeParamKey::fromConfig(cfg);
        cacheEntry.chScaleFingerprints = m_inFlightChFp;
        cacheEntry.acqProcessMode = m_inFlightAcqMode;
        cacheEntry.result = res;
        cacheEntry.generationId = ++m_nextResultGenId;

        WaveformModel *srcModel = forLive
            ? (m_host.liveModel ? m_host.liveModel() : nullptr)
            : (m_host.replayModel ? m_host.replayModel() : nullptr);
        ProtocolPanel *pp = forLive
            ? (m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
            : (m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr);
        const bool partialPreview = forLive && srcModel
            && srcModel->capturePreview().received > 0
            && srcModel->capturePreview().received < srcModel->capturePreview().points;
        // 分段传输前段为空闲电平时先保留上一次非空解码表，避免画面闪烁清空
        const bool keepPrevDuringPartial = partialPreview
            && !res.hasAnyFrames()
            && pp
            && pp->result().hasAnyFrames();

        if (cacheEntry.valid && !keepPrevDuringPartial)
            m_windowCache[side] = cacheEntry;

        const bool stillLive = m_host.isLivePage ? m_host.isLivePage() : forLive;
        if (rev == m_windowRev && m_activeBus == ProtocolBusKind::Serial &&
            forLive == stillLive && m_config.enabled && !keepPrevDuringPartial) {
            pushResultToSide(side, m_config, res, cacheEntry.generationId, true);
            if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
                dock->setSerialOversampleInfo(res.sampleRate, cfg.baudRate);
            if (forLive)
                checkSoftTriggerOnLiveSerial(m_config, res);
        }
        if (m_windowPending) {
            m_windowPending = false;
            if (m_activeBus == ProtocolBusKind::Serial)
                runWindowDecode();
        }
    });

    connect(&m_spiWindowWatcher, &QFutureWatcher<SpiDecodeResult>::finished, this, [this]() {
        m_spiWindowInFlight = false;
        const quint64 rev = m_spiWindowWatcher.property("rev").toULongLong();
        const bool forLive = m_spiWindowWatcher.property("live").toBool();
        const SpiDecoderConfig cfg = m_spiWindowWatcher.property("cfg").value<SpiDecoderConfig>();
        const SpiDecodeResult res = m_spiWindowWatcher.result();

        const int side = forLive ? 0 : 1;
        SpiWindowCacheEntry cacheEntry;
        cacheEntry.valid = res.valid;
        cacheEntry.modelPtr = reinterpret_cast<const WaveformModel *>(m_spiWindowWatcher.property("modelPtr").toULongLong());
        cacheEntry.dataVersion = m_spiWindowWatcher.property("dataVersion").toULongLong();
        cacheEntry.fullStaticBuffer = m_spiWindowWatcher.property("fullStatic").toBool();
        cacheEntry.isRecordReplay = m_spiWindowWatcher.property("isRecordReplay").toBool();
        cacheEntry.recPtr = reinterpret_cast<const SmbReplayRecording *>(m_spiWindowWatcher.property("recPtr").toULongLong());
        cacheEntry.firstPoint = m_spiWindowWatcher.property("firstPoint").toULongLong();
        cacheEntry.endPoint = m_spiWindowWatcher.property("endPoint").toULongLong();
        cacheEntry.baseTimeMs = m_spiWindowWatcher.property("baseTimeMs").toDouble();
        cacheEntry.sampleRate = m_spiWindowWatcher.property("sampleRate").toDouble();
        cacheEntry.paramKey = SpiDecodeParamKey::fromConfig(cfg);
        cacheEntry.chScaleFingerprints = m_spiInFlightChFp;
        cacheEntry.acqProcessMode = m_spiInFlightAcqMode;
        cacheEntry.result = res;
        cacheEntry.generationId = ++m_nextResultGenId;

        WaveformModel *srcModel = forLive
            ? (m_host.liveModel ? m_host.liveModel() : nullptr)
            : (m_host.replayModel ? m_host.replayModel() : nullptr);
        ProtocolPanel *pp = forLive
            ? (m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
            : (m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr);
        const bool partialPreview = forLive && srcModel
            && srcModel->capturePreview().received > 0
            && srcModel->capturePreview().received < srcModel->capturePreview().points;
        const bool keepPrevDuringPartial = partialPreview
            && !res.hasAnyWords()
            && pp
            && pp->spiResult().hasAnyWords();

        if (cacheEntry.valid && !keepPrevDuringPartial)
            m_spiWindowCache[side] = cacheEntry;

        const bool stillLive = m_host.isLivePage ? m_host.isLivePage() : forLive;
        if (rev == m_windowRev && m_activeBus == ProtocolBusKind::Spi &&
            forLive == stillLive && m_spiConfig.enabled && !keepPrevDuringPartial) {
            pushSpiResultToSide(side, m_spiConfig, res, cacheEntry.generationId, true);
            if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
                dock->setSpiSignalInfo(res.sampleRate, res.measuredSclkHz, res.samplesPerSclk);
            if (forLive)
                checkSoftTriggerOnLiveSpi(m_spiConfig, res);
        }
        if (m_spiWindowPending) {
            m_spiWindowPending = false;
            if (m_activeBus == ProtocolBusKind::Spi)
                runWindowDecode();
        }
    });

    connect(&m_busWindowWatcher, &QFutureWatcher<BusDecodeResult>::finished, this, [this]() {
        m_busWindowInFlight = false;
        const quint64 rev = m_busWindowWatcher.property("rev").toULongLong();
        const bool forLive = m_busWindowWatcher.property("live").toBool();
        const ProtocolBusKind bus = static_cast<ProtocolBusKind>(m_busWindowWatcher.property("bus").toInt());
        const BusDecodeResult res = m_busWindowWatcher.result();
        const int side = forLive ? 0 : 1;
        const bool stillLive = m_host.isLivePage ? m_host.isLivePage() : forLive;
        if (rev == m_windowRev && m_activeBus == bus && forLive == stillLive && isActiveBusEnabled()) {
            pushGenericBusResultToSide(side, bus, true, res);
            if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
                dock->setBusOversampleInfo(bus, res.sampleRate);
            if (forLive)
                checkSoftTriggerOnLiveBus(bus, res);
        }
        if (m_busWindowPending) {
            m_busWindowPending = false;
            if (isGenericBusKind(m_activeBus))
                runWindowDecode();
        }
    });
}

ProtocolDecodeController::~ProtocolDecodeController()
{
    shutdown();
}

void ProtocolDecodeController::setHost(const Host &host)
{
    m_host = host;
}

void ProtocolDecodeController::shutdown()
{
    m_debounceTimer.stop();
    m_windowPending = false;
    m_spiWindowPending = false;
    m_busWindowPending = false;
    ++m_fullJobId;
    if (m_activeFullJob.cancel)
        m_activeFullJob.cancel->store(true, std::memory_order_relaxed);
    m_activeFullJob.running = false;
    m_activeFullJob.record.reset();
    if (m_windowWatcher.isRunning()) m_windowWatcher.waitForFinished();
    if (m_spiWindowWatcher.isRunning()) m_spiWindowWatcher.waitForFinished();
    if (m_busWindowWatcher.isRunning()) m_busWindowWatcher.waitForFinished();
    if (auto *pool = ScopeThreadPools::protocolDecodePool())
        pool->waitForDone();
}

void ProtocolDecodeController::invalidateCache()
{
    m_windowCache[0] = {};
    m_windowCache[1] = {};
    m_pinnedRecord = {};
    m_lastUiPush[0] = {};
    m_lastUiPush[1] = {};
    m_spiWindowCache[0] = {};
    m_spiWindowCache[1] = {};
    m_spiPinnedRecord = {};
    m_busPinnedRecord = {};
    m_spiLastUiPush[0] = {};
    m_spiLastUiPush[1] = {};
    m_knownDiskCacheMissKeys.clear();
}

QList<int> ProtocolDecodeController::requiredChannels(const SerialDecoderConfig &cfg) const
{
    QList<int> chs{cfg.chA};
    if (cfg.differential) chs.append(cfg.chB);
    if (cfg.hasRxBus()) {
        chs.append(cfg.rxChA);
        if (cfg.differential) chs.append(cfg.rxChB);
    }
    return chs;
}

QList<int> ProtocolDecodeController::requiredSpiChannels(const SpiDecoderConfig &cfg) const
{
    QList<int> chs{cfg.sclkCh};
    if (cfg.hasMosi() && !chs.contains(cfg.mosiCh)) chs.append(cfg.mosiCh);
    if (cfg.hasMiso() && !chs.contains(cfg.misoCh)) chs.append(cfg.misoCh);
    if (cfg.hasCs() && !chs.contains(cfg.csCh)) chs.append(cfg.csCh);
    return chs;
}

void ProtocolDecodeController::pushResultToSide(int sideIdx, const SerialDecoderConfig &cfg,
                                              const SerialDecodeResult &res, quint64 genId,
                                              bool forcePush)
{
    const int side = (sideIdx == 1) ? 1 : 0;
    const DisplayOverlayKey dispKey = DisplayOverlayKey::fromConfig(cfg);
    if (!forcePush && m_lastUiPush[side].valid &&
        m_lastUiPush[side].resultGenId == genId &&
        m_lastUiPush[side].displayKey == dispKey) {
        return;
    }
    m_lastUiPush[side].valid = true;
    m_lastUiPush[side].resultGenId = genId;
    m_lastUiPush[side].displayKey = dispKey;

    ProtocolPanel *pp = (side == 0)
        ? (m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
        : (m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr);
    PlotArea *area = (side == 0)
        ? (m_host.livePlotArea ? m_host.livePlotArea() : nullptr)
        : (m_host.replayPlotArea ? m_host.replayPlotArea() : nullptr);

    if (pp) pp->setDecodeResult(cfg, res);
    if (area) {
        for (auto *w : area->widgets())
            if (w) w->setSerialDecodeOverlay(cfg, res);
    }
}

void ProtocolDecodeController::pushSpiResultToSide(int sideIdx, const SpiDecoderConfig &cfg,
                                                 const SpiDecodeResult &res, quint64 genId,
                                                 bool forcePush)
{
    const int side = (sideIdx == 1) ? 1 : 0;
    const SpiDisplayOverlayKey dispKey = SpiDisplayOverlayKey::fromConfig(cfg);
    if (!forcePush && m_spiLastUiPush[side].valid &&
        m_spiLastUiPush[side].resultGenId == genId &&
        m_spiLastUiPush[side].displayKey == dispKey) {
        return;
    }
    m_spiLastUiPush[side].valid = true;
    m_spiLastUiPush[side].resultGenId = genId;
    m_spiLastUiPush[side].displayKey = dispKey;

    ProtocolPanel *pp = (side == 0)
        ? (m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
        : (m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr);
    PlotArea *area = (side == 0)
        ? (m_host.livePlotArea ? m_host.livePlotArea() : nullptr)
        : (m_host.replayPlotArea ? m_host.replayPlotArea() : nullptr);

    if (pp) pp->setSpiDecodeResult(cfg, res);
    if (area) {
        for (auto *w : area->widgets())
            if (w) w->setSpiDecodeOverlay(cfg, res);
    }
}

void ProtocolDecodeController::applyCurrentOverlayToWidget(WaveformWidget *w, bool isLive) const
{
    if (!w) return;
    ProtocolPanel *pp = isLive
        ? (m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
        : (m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr);
    if (!pp) return;
    if (isGenericBusKind(m_activeBus)) {
        if (isActiveBusEnabled()) {
            int chA = 0, chB = -1;
            double tHi = 1.65, tLo = 1.65;
            bool showRib = true, showThr = false;
            switch (m_activeBus) {
            case ProtocolBusKind::I2c:
                chA = m_i2cConfig.sclCh; chB = m_i2cConfig.sdaCh;
                tHi = m_i2cConfig.sclThreshV; tLo = m_i2cConfig.sdaThreshV;
                showRib = m_i2cConfig.showBusOverlay; showThr = m_i2cConfig.showThresholdLine;
                break;
            case ProtocolBusKind::Can:
                chA = m_canConfig.chA; chB = m_canConfig.differential ? m_canConfig.chB : -1;
                tHi = m_canConfig.thresholdV; tLo = m_canConfig.thresholdV;
                showRib = m_canConfig.showBusOverlay; showThr = m_canConfig.showThresholdLine;
                break;
            case ProtocolBusKind::Arinc429:
                chA = m_arinc429Config.chA; chB = m_arinc429Config.differential ? m_arinc429Config.chB : -1;
                tHi = m_arinc429Config.highThreshV; tLo = m_arinc429Config.lowThreshV;
                showRib = m_arinc429Config.showBusOverlay; showThr = m_arinc429Config.showThresholdLine;
                break;
            case ProtocolBusKind::Mil1553:
                chA = m_mil1553Config.chA; chB = m_mil1553Config.differential ? m_mil1553Config.chB : -1;
                tHi = m_mil1553Config.highThreshV; tLo = m_mil1553Config.lowThreshV;
                showRib = m_mil1553Config.showBusOverlay; showThr = m_mil1553Config.showThresholdLine;
                break;
            default: break;
            }
            w->setBusDecodeOverlay(m_activeBus, true, showRib, showThr, chA, chB, tHi, tLo, pp->busResult());
        }
    } else if (m_activeBus == ProtocolBusKind::Spi) {
        if (m_spiConfig.enabled)
            w->setSpiDecodeOverlay(m_spiConfig, pp->spiResult());
    } else {
        if (m_config.enabled)
            w->setSerialDecodeOverlay(m_config, pp->result());
    }
}

void ProtocolDecodeController::setConfig(const SerialDecoderConfig &cfg, bool syncPanels)
{
    ++m_windowRev;
    m_config = cfg;
    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (syncPanels && dock)
        dock->syncSerialUi(cfg);
    if (m_activeBus != ProtocolBusKind::Serial)
        return;
    if (cfg.enabled) {
        scheduleDecode();
    } else {
        SerialDecodeResult empty;
        const quint64 emptyGen = ++m_nextResultGenId;
        pushResultToSide(0, cfg, empty, emptyGen, true);
        pushResultToSide(1, cfg, empty, emptyGen, true);
        if (dock)
            dock->setSerialOversampleInfo(0.0, cfg.baudRate);
    }
}

void ProtocolDecodeController::setActiveBus(ProtocolBusKind bus, bool syncPanels)
{
    const bool busChanged = (m_activeBus != bus);
    ++m_windowRev;
    m_debounceTimer.stop();
    m_windowPending = false;
    m_spiWindowPending = false;
    if (busChanged && m_activeFullJob.running) {
        ++m_fullJobId;
        cancelFullRecordDecode();
    }
    m_activeBus = bus;

    m_lastUiPush[0] = {};
    m_lastUiPush[1] = {};
    m_spiLastUiPush[0] = {};
    m_spiLastUiPush[1] = {};

    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (syncPanels && dock) {
        dock->setActiveBus(bus);
        if (bus == ProtocolBusKind::Spi)
            dock->syncSpiUi(m_spiConfig);
        else if (bus == ProtocolBusKind::I2c)
            dock->syncI2cUi(m_i2cConfig);
        else if (bus == ProtocolBusKind::Can)
            dock->syncCanUi(m_canConfig);
        else if (bus == ProtocolBusKind::Arinc429)
            dock->syncArinc429Ui(m_arinc429Config);
        else if (bus == ProtocolBusKind::Mil1553)
            dock->syncMil1553Ui(m_mil1553Config);
        else
            dock->syncSerialUi(m_config);
    }
    if (ProtocolPanel *livePp = m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
        livePp->setActiveBusMode(bus);
    if (ProtocolPanel *replayPp = m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr)
        replayPp->setActiveBusMode(bus);

    if (isActiveBusEnabled()) {
        scheduleDecode();
    } else if (isGenericBusKind(bus)) {
        BusDecodeResult empty;
        empty.bus = bus;
        pushGenericBusResultToSide(0, bus, false, empty);
        pushGenericBusResultToSide(1, bus, false, empty);
        if (dock)
            dock->setBusOversampleInfo(bus, 0.0);
    } else if (bus == ProtocolBusKind::Spi) {
        SpiDecodeResult empty;
        const quint64 emptyGen = ++m_nextResultGenId;
        pushSpiResultToSide(0, m_spiConfig, empty, emptyGen, true);
        pushSpiResultToSide(1, m_spiConfig, empty, emptyGen, true);
        if (dock)
            dock->setSpiSignalInfo(0.0, 0.0, 0.0);
    } else {
        SerialDecodeResult empty;
        const quint64 emptyGen = ++m_nextResultGenId;
        pushResultToSide(0, m_config, empty, emptyGen, true);
        pushResultToSide(1, m_config, empty, emptyGen, true);
        if (dock)
            dock->setSerialOversampleInfo(0.0, m_config.baudRate);
    }
}

void ProtocolDecodeController::setSpiConfig(const SpiDecoderConfig &cfg, bool syncPanels)
{
    ++m_windowRev;
    m_spiConfig = cfg;
    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (syncPanels && dock)
        dock->syncSpiUi(cfg);
    if (m_activeBus != ProtocolBusKind::Spi)
        return;
    if (cfg.enabled) {
        scheduleDecode();
    } else {
        SpiDecodeResult empty;
        const quint64 emptyGen = ++m_nextResultGenId;
        pushSpiResultToSide(0, cfg, empty, emptyGen, true);
        pushSpiResultToSide(1, cfg, empty, emptyGen, true);
        if (dock)
            dock->setSpiSignalInfo(0.0, 0.0, 0.0);
    }
}

void ProtocolDecodeController::setI2cConfig(const I2cDecoderConfig &cfg, bool syncPanels)
{
    ++m_windowRev;
    m_i2cConfig = cfg;
    if (syncPanels) {
        if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
            dock->syncI2cUi(cfg);
    }
    if (m_activeBus != ProtocolBusKind::I2c) return;
    if (cfg.enabled) {
        scheduleDecode();
    } else {
        BusDecodeResult empty; empty.bus = ProtocolBusKind::I2c;
        pushGenericBusResultToSide(0, ProtocolBusKind::I2c, false, empty);
        pushGenericBusResultToSide(1, ProtocolBusKind::I2c, false, empty);
    }
}

void ProtocolDecodeController::setCanConfig(const CanDecoderConfig &cfg, bool syncPanels)
{
    ++m_windowRev;
    m_canConfig = cfg;
    if (syncPanels) {
        if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
            dock->syncCanUi(cfg);
    }
    if (m_activeBus != ProtocolBusKind::Can) return;
    if (cfg.enabled) {
        scheduleDecode();
    } else {
        BusDecodeResult empty; empty.bus = ProtocolBusKind::Can;
        pushGenericBusResultToSide(0, ProtocolBusKind::Can, false, empty);
        pushGenericBusResultToSide(1, ProtocolBusKind::Can, false, empty);
    }
}

void ProtocolDecodeController::setArinc429Config(const Arinc429DecoderConfig &cfg, bool syncPanels)
{
    ++m_windowRev;
    m_arinc429Config = cfg;
    if (syncPanels) {
        if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
            dock->syncArinc429Ui(cfg);
    }
    if (m_activeBus != ProtocolBusKind::Arinc429) return;
    if (cfg.enabled) {
        scheduleDecode();
    } else {
        BusDecodeResult empty; empty.bus = ProtocolBusKind::Arinc429;
        pushGenericBusResultToSide(0, ProtocolBusKind::Arinc429, false, empty);
        pushGenericBusResultToSide(1, ProtocolBusKind::Arinc429, false, empty);
    }
}

void ProtocolDecodeController::setMil1553Config(const Mil1553DecoderConfig &cfg, bool syncPanels)
{
    ++m_windowRev;
    m_mil1553Config = cfg;
    if (syncPanels) {
        if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
            dock->syncMil1553Ui(cfg);
    }
    if (m_activeBus != ProtocolBusKind::Mil1553) return;
    if (cfg.enabled) {
        scheduleDecode();
    } else {
        BusDecodeResult empty; empty.bus = ProtocolBusKind::Mil1553;
        pushGenericBusResultToSide(0, ProtocolBusKind::Mil1553, false, empty);
        pushGenericBusResultToSide(1, ProtocolBusKind::Mil1553, false, empty);
    }
}

GenericBusFullConfig ProtocolDecodeController::currentGenericBusFullConfig() const
{
    GenericBusFullConfig fc;
    fc.bus = m_activeBus;
    fc.i2c = m_i2cConfig;
    fc.can = m_canConfig;
    fc.a429 = m_arinc429Config;
    fc.m1553 = m_mil1553Config;
    return fc;
}

void ProtocolDecodeController::checkSoftTriggerOnLiveSerial(const SerialDecoderConfig &cfg,
                                                            const SerialDecodeResult &res)
{
    auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (!dock || !res.hasAnyFrames()) return;
    const ProtocolErrorMonitorConfig mc = dock->monitorConfig();
    if (!mc.stopAcquisitionOnHit) return;

    const QVector<quint32> pat = parseHexTokens(mc.matchHexPattern);
    const quint64 n = res.frameCount();
    int matchPos[2] = {0, 0};
    for (quint64 i = 0; i < n; ++i) {
        const SerialDecodedFrame f = res.frameAt(i);
        QString reason;
        if (mc.catchBreak && f.isBreak) reason = QStringLiteral("BREAK");
        else if (mc.catchParityErr && f.parityError) reason = QStringLiteral("校验错误");
        else if (mc.catchFramingErr && f.framingError) reason = QStringLiteral("帧格式错");
        else if (!pat.isEmpty()) {
            const int b = (f.busId == 1) ? 1 : 0;
            if (f.value == pat.at(matchPos[b])) {
                ++matchPos[b];
            } else {
                matchPos[b] = (f.value == pat.at(0)) ? 1 : 0;
            }
            if (matchPos[b] >= pat.size())
                reason = QStringLiteral("特征匹配");
        }
        if (!reason.isEmpty()) {
            const QString summary = QStringLiteral("%1 0x%2 · %3")
                .arg(f.busLabel(cfg.protocol), f.formatValue(SerialDisplayRadix::Hex, cfg.dataBits), reason);
            emit softTriggerHit(ProtocolBusKind::Serial, f.startTimeMs, f.endTimeMs,
                                int(qMin<quint64>(i, 0x7FFFFFFFULL)), summary);
            return;
        }
    }
    if (cfg.decodeModbusRtu && mc.catchParityErr) {
        const quint64 np = res.packetCount();
        for (quint64 pIdx = 0; pIdx < np; ++pIdx) {
            bool mbErr = false;
            const QString mbTxt = res.formatPacketModbus(pIdx, &mbErr);
            if (mbErr) {
                const SerialDecodedPacket p = res.packetHeaderAt(pIdx);
                emit softTriggerHit(ProtocolBusKind::Serial, p.startTimeMs, p.endTimeMs,
                                    p.firstFrameIdx, QStringLiteral("Modbus CRC错 · %1").arg(mbTxt));
                return;
            }
        }
    }
}

void ProtocolDecodeController::checkSoftTriggerOnLiveSpi(const SpiDecoderConfig &cfg,
                                                         const SpiDecodeResult &res)
{
    auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (!dock || !res.hasAnyWords()) return;
    const ProtocolErrorMonitorConfig mc = dock->monitorConfig();
    if (!mc.stopAcquisitionOnHit) return;

    const QVector<quint32> pat = parseHexTokens(mc.matchHexPattern);
    const quint64 n = res.wordCount();
    int mosiPos = 0, misoPos = 0;
    for (quint64 i = 0; i < n; ++i) {
        const SpiDecodedWord w = res.wordAt(i);
        QString reason;
        if (mc.catchIncompleteWord && w.incompleteWord) reason = QStringLiteral("SPI残缺字");
        else if (mc.catchClkGlitch && w.clkGlitchWarning) reason = QStringLiteral("SPI时钟毛刺");
        else if (!pat.isEmpty()) {
            if (w.hasMosi) {
                mosiPos = (w.mosiValue == pat.at(mosiPos)) ? (mosiPos + 1) : ((w.mosiValue == pat.at(0)) ? 1 : 0);
                if (mosiPos >= pat.size()) reason = QStringLiteral("特征匹配");
            }
            if (reason.isEmpty() && w.hasMiso) {
                misoPos = (w.misoValue == pat.at(misoPos)) ? (misoPos + 1) : ((w.misoValue == pat.at(0)) ? 1 : 0);
                if (misoPos >= pat.size()) reason = QStringLiteral("特征匹配");
            }
        }
        if (!reason.isEmpty()) {
            const QString summary = QStringLiteral("SPI Tx#%1 (%2b) · %3")
                .arg(w.transactionId + 1).arg(cfg.wordBits).arg(reason);
            emit softTriggerHit(ProtocolBusKind::Spi, w.startTimeMs, w.endTimeMs,
                                int(qMin<quint64>(i, 0x7FFFFFFFULL)), summary);
            return;
        }
    }
}

void ProtocolDecodeController::checkSoftTriggerOnLiveBus(ProtocolBusKind bus,
                                                         const BusDecodeResult &res)
{
    auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (!dock || !res.hasAnyFrames()) return;
    const ProtocolErrorMonitorConfig mc = dock->monitorConfig();
    if (!mc.stopAcquisitionOnHit) return;

    const QVector<quint32> pat = parseHexTokens(mc.matchHexPattern);
    const quint64 n = res.frameCount();
    for (quint64 i = 0; i < n; ++i) {
        const BusDecodedFrame f = res.frameAt(i);
        QString reason;
        if (mc.catchGenericBusErr && f.hasError) {
            reason = f.statusText.isEmpty() ? QStringLiteral("协议错误") : f.statusText;
        } else if (!pat.isEmpty()) {
            bool hit = false;
            if (pat.size() == 1) {
                if (f.primaryId == pat.at(0) || f.payloadValues.contains(pat.at(0)))
                    hit = true;
            } else {
                QVector<quint32> seq;
                seq.reserve(1 + f.payloadValues.size());
                seq.append(f.primaryId);
                for (quint32 v : f.payloadValues) seq.append(v);
                for (int s = 0; s + pat.size() <= seq.size(); ++s) {
                    bool ok = true;
                    for (int k = 0; k < pat.size(); ++k) {
                        if (seq.at(s + k) != pat.at(k)) { ok = false; break; }
                    }
                    if (ok) { hit = true; break; }
                }
            }
            if (hit) reason = QStringLiteral("特征匹配");
        }
        if (!reason.isEmpty()) {
            const QString summary = QStringLiteral("%1 %2 %3 · %4")
                .arg(f.typeTag, f.idText, f.dataText, reason).simplified();
            emit softTriggerHit(bus, f.startTimeMs, f.endTimeMs,
                                int(qMin<quint64>(i, 0x7FFFFFFFULL)), summary);
            return;
        }
    }
}

bool ProtocolDecodeController::isActiveBusEnabled() const
{
    switch (m_activeBus) {
    case ProtocolBusKind::Spi:      return m_spiConfig.enabled;
    case ProtocolBusKind::I2c:      return m_i2cConfig.enabled;
    case ProtocolBusKind::Can:      return m_canConfig.enabled;
    case ProtocolBusKind::Arinc429: return m_arinc429Config.enabled;
    case ProtocolBusKind::Mil1553:  return m_mil1553Config.enabled;
    case ProtocolBusKind::Serial:
    default:                        return m_config.enabled;
    }
}

void ProtocolDecodeController::setActiveBusEnabled(bool enabled, bool syncPanels)
{
    switch (m_activeBus) {
    case ProtocolBusKind::Spi: {
        SpiDecoderConfig cfg = m_spiConfig;
        cfg.enabled = enabled;
        setSpiConfig(cfg, syncPanels);
        break;
    }
    case ProtocolBusKind::I2c: {
        I2cDecoderConfig cfg = m_i2cConfig;
        cfg.enabled = enabled;
        setI2cConfig(cfg, syncPanels);
        break;
    }
    case ProtocolBusKind::Can: {
        CanDecoderConfig cfg = m_canConfig;
        cfg.enabled = enabled;
        setCanConfig(cfg, syncPanels);
        break;
    }
    case ProtocolBusKind::Arinc429: {
        Arinc429DecoderConfig cfg = m_arinc429Config;
        cfg.enabled = enabled;
        setArinc429Config(cfg, syncPanels);
        break;
    }
    case ProtocolBusKind::Mil1553: {
        Mil1553DecoderConfig cfg = m_mil1553Config;
        cfg.enabled = enabled;
        setMil1553Config(cfg, syncPanels);
        break;
    }
    case ProtocolBusKind::Serial:
    default: {
        SerialDecoderConfig cfg = m_config;
        cfg.enabled = enabled;
        setConfig(cfg, syncPanels);
        break;
    }
    }
}

void ProtocolDecodeController::scheduleDecode()
{
    if (!isActiveBusEnabled()) return;
    if (!m_debounceTimer.isActive())
        m_debounceTimer.start();
}

void ProtocolDecodeController::runWindowDecode()
{
    if (isGenericBusKind(m_activeBus))
        runGenericBusWindowDecode();
    else if (m_activeBus == ProtocolBusKind::Spi)
        runSpiWindowDecode();
    else
        runSerialWindowDecode();
}

void ProtocolDecodeController::pushGenericBusResultToSide(int sideIdx, ProtocolBusKind bus, bool enabled,
                                                          const BusDecodeResult &res)
{
    ProtocolPanel *pp = (sideIdx == 0)
        ? (m_host.liveProtocolPanel ? m_host.liveProtocolPanel() : nullptr)
        : (m_host.replayProtocolPanel ? m_host.replayProtocolPanel() : nullptr);
    PlotArea *area = (sideIdx == 0)
        ? (m_host.livePlotArea ? m_host.livePlotArea() : nullptr)
        : (m_host.replayPlotArea ? m_host.replayPlotArea() : nullptr);

    if (pp) pp->setBusDecodeResult(bus, enabled, res);
    if (!area) return;

    int chA = 0, chB = -1;
    double tHi = 1.65, tLo = 1.65;
    bool showRib = true, showThr = false;
    switch (bus) {
    case ProtocolBusKind::I2c:
        chA = m_i2cConfig.sclCh; chB = m_i2cConfig.sdaCh;
        tHi = m_i2cConfig.sclThreshV; tLo = m_i2cConfig.sdaThreshV;
        showRib = m_i2cConfig.showBusOverlay; showThr = m_i2cConfig.showThresholdLine;
        break;
    case ProtocolBusKind::Can:
        chA = m_canConfig.chA; chB = m_canConfig.differential ? m_canConfig.chB : -1;
        tHi = m_canConfig.thresholdV; tLo = m_canConfig.thresholdV;
        showRib = m_canConfig.showBusOverlay; showThr = m_canConfig.showThresholdLine;
        break;
    case ProtocolBusKind::Arinc429:
        chA = m_arinc429Config.chA; chB = m_arinc429Config.differential ? m_arinc429Config.chB : -1;
        tHi = m_arinc429Config.highThreshV; tLo = m_arinc429Config.lowThreshV;
        showRib = m_arinc429Config.showBusOverlay; showThr = m_arinc429Config.showThresholdLine;
        break;
    case ProtocolBusKind::Mil1553:
        chA = m_mil1553Config.chA; chB = m_mil1553Config.differential ? m_mil1553Config.chB : -1;
        tHi = m_mil1553Config.highThreshV; tLo = m_mil1553Config.lowThreshV;
        showRib = m_mil1553Config.showBusOverlay; showThr = m_mil1553Config.showThresholdLine;
        break;
    default: break;
    }
    for (WaveformWidget *w : area->widgets()) {
        if (w) w->setBusDecodeOverlay(bus, enabled, showRib, showThr, chA, chB, tHi, tLo, res);
    }
}

void ProtocolDecodeController::runGenericBusWindowDecode()
{
    if (!isActiveBusEnabled()) return;
    if (m_busWindowInFlight) {
        m_busWindowPending = true;
        return;
    }
    WaveformModel *model = m_host.currentModel ? m_host.currentModel() : nullptr;
    PlotArea *area = m_host.currentPlotArea ? m_host.currentPlotArea() : nullptr;
    WaveformWidget *plot = area ? area->activeWidget() : nullptr;
    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    if (!model || !plot) return;

    const ProtocolBusKind bus = m_activeBus;
    const bool isLive = m_host.isLivePage ? m_host.isLivePage() : true;
    const int side = isLive ? 0 : 1;

    QList<int> reqChs;
    bool validCfg = false;
    switch (bus) {
    case ProtocolBusKind::I2c:
        validCfg = m_i2cConfig.isValid(32);
        reqChs = {m_i2cConfig.sclCh, m_i2cConfig.sdaCh};
        break;
    case ProtocolBusKind::Can:
        validCfg = m_canConfig.isValid(32);
        reqChs = {m_canConfig.chA};
        if (m_canConfig.differential) reqChs.append(m_canConfig.chB);
        break;
    case ProtocolBusKind::Arinc429:
        validCfg = m_arinc429Config.isValid(32);
        reqChs = {m_arinc429Config.chA};
        if (m_arinc429Config.differential) reqChs.append(m_arinc429Config.chB);
        break;
    case ProtocolBusKind::Mil1553:
        validCfg = m_mil1553Config.isValid(32);
        reqChs = {m_mil1553Config.chA};
        if (m_mil1553Config.differential) reqChs.append(m_mil1553Config.chB);
        break;
    default: break;
    }
    if (!validCfg) {
        BusDecodeResult empty;
        empty.bus = bus;
        empty.summaryNote = QStringLiteral("通道或参数配置冲突，请检查通道选择");
        pushGenericBusResultToSide(side, bus, true, empty);
        return;
    }

    // 级联缓存 1：SMB 长记录正在后台流式全记录解码、已钉住全记录结果，或本地已有 .wddec 持久化缓存（0 ms 秒开）
    if (plot->isRecordReplay()) {
        if (const auto rec = plot->replayRecordShared()) {
            std::array<SerialDecoder::ChannelScaling, 32> scaling{};
            for (int ch = 0; ch < 32; ++ch) {
                const auto &cd = model->channel(ch);
                const double probe = cd.probe > 0 ? cd.probe : 1.0;
                scaling[ch].scale = rec->info.channelScaleVPerLsb(ch) * probe;
                scaling[ch].offset = rec->info.channelOffsetV(ch) * probe;
                scaling[ch].inverted = cd.inverted;
                scaling[ch].grounded = (cd.coupling == CouplingMode::GND);
            }
            const GenericBusFullConfig fullCfg = currentGenericBusFullConfig();
            const QString diskKey = SmbProtocolEngine::computeGenericBusCacheKey(*rec, fullCfg, scaling);

            if (m_activeFullJob.running &&
                m_activeFullJob.bus == bus &&
                m_activeFullJob.directory == rec->info.directory &&
                m_activeFullJob.recordId == rec->info.recordId &&
                m_activeFullJob.round == rec->round &&
                m_activeFullJob.busCacheKey == diskKey) {
                return;
            }
            if (m_busPinnedRecord.valid &&
                m_busPinnedRecord.bus == bus &&
                m_busPinnedRecord.directory == rec->info.directory &&
                m_busPinnedRecord.recordId == rec->info.recordId &&
                m_busPinnedRecord.round == rec->round &&
                m_busPinnedRecord.totalPoints == rec->totalPoints &&
                fuzzyEq(m_busPinnedRecord.triggerMs, plot->recordTriggerMs()) &&
                m_busPinnedRecord.cacheKey == diskKey) {
                ++m_cacheHits;
                ++m_windowRev;
                if (dock) dock->setBusOversampleInfo(bus, rec->info.effectiveSampleRateHz());
                pushGenericBusResultToSide(side, bus, true, m_busPinnedRecord.result);
                return;
            }
            if (!m_knownDiskCacheMissKeys.contains(diskKey)) {
                BusDecodeResult cachedRes;
                if (SmbProtocolEngine::tryOpenCachedGenericBus(*rec, fullCfg, scaling,
                                                               plot->recordTriggerMs(), cachedRes)) {
                    ++m_cacheHits;
                    ++m_windowRev;
                    m_busPinnedRecord.valid = true;
                    m_busPinnedRecord.bus = bus;
                    m_busPinnedRecord.directory = rec->info.directory;
                    m_busPinnedRecord.recordId = rec->info.recordId;
                    m_busPinnedRecord.round = rec->round;
                    m_busPinnedRecord.totalPoints = rec->totalPoints;
                    m_busPinnedRecord.triggerMs = plot->recordTriggerMs();
                    m_busPinnedRecord.cacheKey = diskKey;
                    m_busPinnedRecord.result = cachedRes;
                    m_busPinnedRecord.generationId = ++m_nextResultGenId;
                    if (dock) {
                        dock->setBusOversampleInfo(bus, rec->info.effectiveSampleRateHz());
                        dock->setFullDecodeProgress(
                            false, 100,
                            QStringLiteral("已自动复用历史解析缓存：%1 条 %2 记录（0 ms 秒开）")
                                .arg(cachedRes.frameCount())
                                .arg(BusProtocolDecoders::busDisplayName(bus)));
                    }
                    pushGenericBusResultToSide(side, bus, true, cachedRes);
                    return;
                }
                if (m_knownDiskCacheMissKeys.size() > 256)
                    m_knownDiskCacheMissKeys.clear();
                m_knownDiskCacheMissKeys.insert(diskKey);
            }
        }
    }

    const WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(model, plot, reqChs, 16, 1000000, true);
    if (!ext.ok) {
        if (dock && ext.sampleRate > 0.0)
            dock->setBusOversampleInfo(bus, ext.sampleRate);
        BusDecodeResult empty;
        empty.bus = bus;
        empty.sampleRate = ext.sampleRate;
        empty.overviewTooCoarse = ext.overviewTooCoarse;
        empty.summaryNote = ext.overviewTooCoarse
            ? QStringLiteral("概览降采样区间不解码，请放大至 1:1 采样窗口或点击“全记录后台解码”")
            : QStringLiteral("当前窗口无足够采样数据");
        pushGenericBusResultToSide(side, bus, true, empty);
        return;
    }

    if (dock)
        dock->setBusOversampleInfo(bus, ext.sampleRate);

    const quint64 rev = m_windowRev;
    const double rate = ext.sampleRate;
    const double baseMs = ext.baseTimeMs;
    const I2cDecoderConfig i2cCfg = m_i2cConfig;
    const CanDecoderConfig canCfg = m_canConfig;
    const Arinc429DecoderConfig a429Cfg = m_arinc429Config;
    const Mil1553DecoderConfig m1553Cfg = m_mil1553Config;

    m_busWindowInFlight = true;
    m_busWindowWatcher.setProperty("rev", rev);
    m_busWindowWatcher.setProperty("live", isLive);
    m_busWindowWatcher.setProperty("bus", int(bus));

    auto *pool = ScopeThreadPools::protocolDecodePool();
    QFuture<BusDecodeResult> fut = QtConcurrent::run(
        pool, [bus, ext, rate, baseMs, i2cCfg, canCfg, a429Cfg, m1553Cfg]() -> BusDecodeResult {
            switch (bus) {
            case ProtocolBusKind::I2c:
                return BusProtocolDecoders::decodeI2c(
                    i2cCfg, rate, baseMs, ext.channels.value(i2cCfg.sclCh), ext.channels.value(i2cCfg.sdaCh));
            case ProtocolBusKind::Can:
                return BusProtocolDecoders::decodeCan(
                    canCfg, rate, baseMs, ext.channels.value(canCfg.chA),
                    canCfg.differential ? ext.channels.value(canCfg.chB) : QVector<double>());
            case ProtocolBusKind::Arinc429:
                return BusProtocolDecoders::decodeArinc429(
                    a429Cfg, rate, baseMs, ext.channels.value(a429Cfg.chA),
                    a429Cfg.differential ? ext.channels.value(a429Cfg.chB) : QVector<double>());
            case ProtocolBusKind::Mil1553:
                return BusProtocolDecoders::decodeMil1553(
                    m1553Cfg, rate, baseMs, ext.channels.value(m1553Cfg.chA),
                    m1553Cfg.differential ? ext.channels.value(m1553Cfg.chB) : QVector<double>());
            default:
                return BusDecodeResult{};
            }
        });
    m_busWindowWatcher.setFuture(fut);
}

void ProtocolDecodeController::runSerialWindowDecode()
{
    if (!m_config.enabled) return;
    if (m_windowInFlight) {
        m_windowPending = true;
        return;
    }

    WaveformModel *model = m_host.currentModel ? m_host.currentModel() : nullptr;
    PlotArea *area = m_host.currentPlotArea ? m_host.currentPlotArea() : nullptr;
    WaveformWidget *plot = area ? area->activeWidget() : nullptr;
    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    ProtocolPanel *pp = m_host.currentProtocolPanel ? m_host.currentProtocolPanel() : nullptr;
    if (!model || !plot || !pp) return;

    const bool isLive = m_host.liveModel ? (model == m_host.liveModel()) : true;
    const int side = isLive ? 0 : 1;
    const SerialDecoderConfig cfg = m_config;
    const DecodeParamKey paramKey = DecodeParamKey::fromConfig(cfg);

    auto validCh = [model](int ch) { return ch >= 0 && ch < model->numChannels(); };
    bool cfgValid = validCh(cfg.chA);
    if (cfg.differential && (!validCh(cfg.chB) || cfg.chA == cfg.chB)) cfgValid = false;
    if (cfg.hasRxBus()) {
        if (!validCh(cfg.rxChA)) cfgValid = false;
        if (cfg.differential && (!validCh(cfg.rxChB) || cfg.rxChA == cfg.rxChB)) cfgValid = false;
    }
    if (!cfgValid) {
        SerialDecodeResult empty;
        pushResultToSide(side, cfg, empty, ++m_nextResultGenId, true);
        return;
    }

    // 分段接收未完时若前轮已有非空解码结果，先冻结显示等待整帧传完，彻底消除预览闪烁/缺尾
    if (!plot->isRecordReplay() &&
        model->capturePreview().received > 0 &&
        model->capturePreview().received < model->capturePreview().points &&
        pp->result().hasAnyFrames()) {
        return;
    }

    // 级联缓存 1：SMB 长记录正在后台流式全记录解码或已钉住全记录结果 -> 零闪烁 O(1) 命中
    if (plot->isRecordReplay()) {
        if (const auto rec = plot->replayRecordShared()) {
            const auto fp = recordChannelFingerprints(model, rec.get(), cfg);
            if (m_activeFullJob.running &&
                m_activeFullJob.bus == ProtocolBusKind::Serial &&
                m_activeFullJob.directory == rec->info.directory &&
                m_activeFullJob.recordId == rec->info.recordId &&
                m_activeFullJob.round == rec->round &&
                m_activeFullJob.serParamKey == paramKey &&
                m_activeFullJob.chScaleFingerprints == fp) {
                return;
            }
            if (m_pinnedRecord.valid &&
                m_pinnedRecord.directory == rec->info.directory &&
                m_pinnedRecord.recordId == rec->info.recordId &&
                m_pinnedRecord.round == rec->round &&
                m_pinnedRecord.totalPoints == rec->totalPoints &&
                fuzzyEq(m_pinnedRecord.triggerMs, plot->recordTriggerMs()) &&
                m_pinnedRecord.paramKey == paramKey &&
                m_pinnedRecord.chScaleFingerprints == fp) {
                ++m_cacheHits;
                ++m_windowRev;
                if (dock) dock->setSerialOversampleInfo(rec->info.effectiveSampleRateHz(), cfg.baudRate);
                pushResultToSide(side, cfg, m_pinnedRecord.result, m_pinnedRecord.generationId, false);
                return;
            }
            // 级联缓存 1B：自动检测本地 .wddec 持久化缓存（跨记录切换 / 重启软件均 0 ms 秒开，绝不要求重复解析！）
            std::array<SerialDecoder::ChannelScaling, 32> scaling{};
            for (int ch = 0; ch < 32; ++ch) {
                const auto &cd = model->channel(ch);
                const double probe = cd.probe > 0 ? cd.probe : 1.0;
                scaling[ch].scale = rec->info.channelScaleVPerLsb(ch) * probe;
                scaling[ch].offset = rec->info.channelOffsetV(ch) * probe;
                scaling[ch].inverted = cd.inverted;
                scaling[ch].grounded = (cd.coupling == CouplingMode::GND);
            }
            const QString diskKey = SmbProtocolEngine::computeSerialCacheKey(*rec, cfg, scaling);
            if (!m_knownDiskCacheMissKeys.contains(diskKey)) {
                SerialDecodeResult cachedRes;
                if (SmbProtocolEngine::tryOpenCachedSerial(*rec, cfg, scaling, plot->recordTriggerMs(), cachedRes)) {
                    ++m_cacheHits;
                    ++m_windowRev;
                    m_pinnedRecord.valid = true;
                    m_pinnedRecord.directory = rec->info.directory;
                    m_pinnedRecord.recordId = rec->info.recordId;
                    m_pinnedRecord.round = rec->round;
                    m_pinnedRecord.totalPoints = rec->totalPoints;
                    m_pinnedRecord.triggerMs = plot->recordTriggerMs();
                    m_pinnedRecord.paramKey = paramKey;
                    m_pinnedRecord.chScaleFingerprints = fp;
                    m_pinnedRecord.result = cachedRes;
                    m_pinnedRecord.generationId = ++m_nextResultGenId;
                    if (dock) {
                        dock->setSerialOversampleInfo(rec->info.effectiveSampleRateHz(), cfg.baudRate);
                        dock->setFullDecodeProgress(
                            false, 100,
                            QStringLiteral("已自动复用历史解析缓存：%1 帧 / %2 包（0 ms 秒开）")
                                .arg(cachedRes.frameCount()).arg(cachedRes.packetCount()));
                    }
                    pushResultToSide(side, cfg, cachedRes, m_pinnedRecord.generationId, true);
                    return;
                }
                if (m_knownDiskCacheMissKeys.size() > 256)
                    m_knownDiskCacheMissKeys.clear();
                m_knownDiskCacheMissKeys.insert(diskKey);
            }
        }
    }

    const auto chFp = modelChannelFingerprints(model, cfg);
    const int procMode = int(model->acqProcessMode());

    // 级联缓存 2A：整段静态捕获/离线文件已全量解码 -> 直接零提数 0ms 命中
    WindowCacheEntry &cache = m_windowCache[side];
    if (cache.valid &&
        cache.fullStaticBuffer &&
        !plot->isRecordReplay() &&
        !model->capturePreview().received &&
        cache.modelPtr == model &&
        cache.dataVersion == model->dataVersion() &&
        cache.paramKey == paramKey &&
        cache.chScaleFingerprints == chFp &&
        cache.acqProcessMode == procMode) {
        ++m_cacheHits;
        ++m_windowRev;
        if (dock) dock->setSerialOversampleInfo(cache.sampleRate, cfg.baudRate);
        pushResultToSide(side, cfg, cache.result, cache.generationId, false);
        return;
    }

    // 级联缓存 2A-Miss：静态定长捕获或离线文件无条件对整段缓冲分块流式解码（不受屏幕缩放与 262,144 上限截断）
    if (!plot->isRecordReplay() && !model->capturePreview().received) {
        const auto &completed = model->completedCapture();
        const bool hasCompleted = (completed.received > 0 && completed.sampleRate > 0);
        auto isStaticCh = [&](int ch) -> bool {
            if (!validCh(ch)) return false;
            const auto &cd = model->channelInfo(ch);
            if (hasCompleted)
                return (completed.mask & (1u << ch)) != 0 && !cd.samples.isEmpty();
            return (cd.offlineData || !cd.ring) && !cd.samples.isEmpty();
        };
        const bool txStatic = isStaticCh(cfg.chA) && (!cfg.differential || isStaticCh(cfg.chB));
        const double rate = hasCompleted ? completed.sampleRate : model->channelInfo(cfg.chA).sampleRate;
        if (txStatic && rate > 0.0) {
            int totalPts = model->channelInfo(cfg.chA).samples.size();
            if (hasCompleted) totalPts = qMin(totalPts, completed.points);
            if (cfg.differential) totalPts = qMin(totalPts, model->channelInfo(cfg.chB).samples.size());
            if (totalPts >= 8) {
                const double baseTimeMs = hasCompleted
                    ? (-completed.triggerPointExact * 1000.0 / rate)
                    : (model->captureEndMs() - double(totalPts) * 1000.0 / rate);
                if (dock) dock->setSerialOversampleInfo(rate, cfg.baudRate);

                ++m_cacheMisses;
                m_windowInFlight = true;
                m_windowPending = false;
                const quint64 rev = ++m_windowRev;
                m_inFlightChFp = chFp;
                m_inFlightAcqMode = procMode;

                m_windowWatcher.setProperty("rev", QVariant::fromValue(rev));
                m_windowWatcher.setProperty("live", isLive);
                m_windowWatcher.setProperty("cfg", QVariant::fromValue(cfg));
                m_windowWatcher.setProperty("modelPtr", QVariant::fromValue(quint64(reinterpret_cast<quintptr>(model))));
                m_windowWatcher.setProperty("dataVersion", QVariant::fromValue(model->dataVersion()));
                m_windowWatcher.setProperty("fullStatic", true);
                m_windowWatcher.setProperty("isRecordReplay", false);
                m_windowWatcher.setProperty("recPtr", QVariant::fromValue(quint64(0)));
                m_windowWatcher.setProperty("firstPoint", QVariant::fromValue(quint64(0)));
                m_windowWatcher.setProperty("endPoint", QVariant::fromValue(quint64(totalPts)));
                m_windowWatcher.setProperty("baseTimeMs", baseTimeMs);
                m_windowWatcher.setProperty("sampleRate", rate);

                const bool rxAvail = cfg.hasRxBus() &&
                    isStaticCh(cfg.rxChA) &&
                    (!cfg.differential || isStaticCh(cfg.rxChB)) &&
                    model->channelInfo(cfg.rxChA).samples.size() >= 4 &&
                    (!cfg.differential || model->channelInfo(cfg.rxChB).samples.size() == model->channelInfo(cfg.rxChA).samples.size());

                QVector<double> procA, procB, procRxA, procRxB;
                bool useProc = false;
                if (model->acqProcessMode() != AcqProcessMode::Sample) {
                    useProc = model->getProcessedSeries(cfg.chA, procA) && procA.size() >= totalPts;
                    if (useProc && procA.size() > totalPts) procA.resize(totalPts);
                    if (useProc && cfg.differential) {
                        useProc = model->getProcessedSeries(cfg.chB, procB) && procB.size() >= totalPts;
                        if (useProc && procB.size() > totalPts) procB.resize(totalPts);
                    }
                    if (useProc && rxAvail) {
                        const int rxPts = hasCompleted
                            ? qMin(model->channelInfo(cfg.rxChA).samples.size(), completed.points)
                            : model->channelInfo(cfg.rxChA).samples.size();
                        if (rxPts >= 4 && model->getProcessedSeries(cfg.rxChA, procRxA) && procRxA.size() >= rxPts) {
                            if (procRxA.size() > rxPts) procRxA.resize(rxPts);
                            if (cfg.differential) {
                                if (!model->getProcessedSeries(cfg.rxChB, procRxB) || procRxB.size() < rxPts)
                                    procRxA.clear();
                                else if (procRxB.size() > rxPts)
                                    procRxB.resize(rxPts);
                            }
                        } else {
                            procRxA.clear();
                        }
                    }
                }

                if (useProc) {
                    m_windowWatcher.setFuture(QtConcurrent::run(
                        ScopeThreadPools::computePool(),
                        [cfg, rate, baseTimeMs, procA, procB, procRxA, procRxB]() {
                            return SerialDecoder::decodeBuffer(cfg, rate, baseTimeMs, procA, procB, procRxA, procRxB);
                        }));
                } else {
                    SerialDecoder::RawChannelInput rawA = makeRawChannelInput(model, cfg.chA, totalPts, hasCompleted, rate);
                    SerialDecoder::RawChannelInput rawB;
                    if (cfg.differential) rawB = makeRawChannelInput(model, cfg.chB, totalPts, hasCompleted, rate);
                    SerialDecoder::RawChannelInput rawRxA, rawRxB;
                    if (rxAvail) {
                        const int rxPts = hasCompleted
                            ? qMin(model->channelInfo(cfg.rxChA).samples.size(), completed.points)
                            : model->channelInfo(cfg.rxChA).samples.size();
                        if (rxPts >= 4) {
                            rawRxA = makeRawChannelInput(model, cfg.rxChA, rxPts, hasCompleted, rate);
                            if (cfg.differential) rawRxB = makeRawChannelInput(model, cfg.rxChB, rxPts, hasCompleted, rate);
                        }
                    }
                    m_windowWatcher.setFuture(QtConcurrent::run(
                        ScopeThreadPools::computePool(),
                        [cfg, rate, baseTimeMs, rawA, rawB, rawRxA, rawRxB]() {
                            return SerialDecoder::decodeRawCapture(cfg, rate, baseTimeMs, rawA, rawB, rawRxA, rawRxB);
                        }));
                }
                return;
            }
        }
    }

    const int padSamples = qMax(16, int(std::ceil(qMax(1000.0, model->channelInfo(cfg.chA).sampleRate)
                                                  * 40.0 / qMax(50, cfg.baudRate))));
    const QList<int> reqChs = requiredChannels(cfg);
    WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(model, plot, reqChs, padSamples, 1048576, true);
    if (!ext.ok && !ext.overviewTooCoarse && cfg.hasRxBus()) {
        QList<int> txOnly{cfg.chA};
        if (cfg.differential) txOnly.append(cfg.chB);
        const WaveDataView::ChannelWindow txExt =
            WaveDataView::extractChannels(model, plot, txOnly, padSamples, 1048576, true);
        if (txExt.ok || txExt.overviewTooCoarse)
            ext = txExt;
    }

    if (dock) dock->setSerialOversampleInfo(ext.sampleRate, cfg.baudRate);

    if (ext.overviewTooCoarse) {
        SerialDecodeResult res;
        res.valid = true;
        res.overviewTooCoarse = true;
        res.sampleRate = ext.sampleRate;
        res.summaryNote = QStringLiteral("概览降采样区间，未解码");
        pushResultToSide(side, cfg, res, ++m_nextResultGenId, true);
        return;
    }
    if (!ext.ok) {
        if (model->capturePreview().received > 0 &&
            model->capturePreview().received < model->capturePreview().points) {
            return;
        }
        SerialDecodeResult res;
        res.sampleRate = ext.sampleRate;
        pushResultToSide(side, cfg, res, ++m_nextResultGenId, true);
        return;
    }

    // 级联缓存 2B：窗口切片未发生变化
    if (cache.valid &&
        cache.modelPtr == model &&
        cache.dataVersion == model->dataVersion() &&
        cache.isRecordReplay == ext.isRecordReplay &&
        cache.recPtr == plot->replayRecord() &&
        cache.firstPoint == ext.firstPoint &&
        cache.endPoint == ext.endPoint &&
        fuzzyEq(cache.baseTimeMs, ext.baseTimeMs) &&
        fuzzyEq(cache.sampleRate, ext.sampleRate) &&
        cache.paramKey == paramKey &&
        cache.chScaleFingerprints == chFp &&
        cache.acqProcessMode == procMode) {
        ++m_cacheHits;
        ++m_windowRev;
        pushResultToSide(side, cfg, cache.result, cache.generationId, false);
        return;
    }

    ++m_cacheMisses;
    m_windowInFlight = true;
    m_windowPending = false;
    const quint64 rev = ++m_windowRev;
    m_inFlightChFp = chFp;
    m_inFlightAcqMode = procMode;

    m_windowWatcher.setProperty("rev", QVariant::fromValue(rev));
    m_windowWatcher.setProperty("live", isLive);
    m_windowWatcher.setProperty("cfg", QVariant::fromValue(cfg));
    m_windowWatcher.setProperty("modelPtr", QVariant::fromValue(quint64(reinterpret_cast<quintptr>(model))));
    m_windowWatcher.setProperty("dataVersion", QVariant::fromValue(model->dataVersion()));
    m_windowWatcher.setProperty("fullStatic", ext.fullStaticBuffer);
    m_windowWatcher.setProperty("isRecordReplay", ext.isRecordReplay);
    m_windowWatcher.setProperty("recPtr", QVariant::fromValue(quint64(reinterpret_cast<quintptr>(plot->replayRecord()))));
    m_windowWatcher.setProperty("firstPoint", QVariant::fromValue(ext.firstPoint));
    m_windowWatcher.setProperty("endPoint", QVariant::fromValue(ext.endPoint));
    m_windowWatcher.setProperty("baseTimeMs", ext.baseTimeMs);
    m_windowWatcher.setProperty("sampleRate", ext.sampleRate);

    const QVector<double> chA = ext.channels.value(cfg.chA);
    const QVector<double> chB = cfg.differential ? ext.channels.value(cfg.chB) : QVector<double>();
    const QVector<double> rxA = cfg.hasRxBus() ? ext.channels.value(cfg.rxChA) : QVector<double>();
    const QVector<double> rxB = (cfg.hasRxBus() && cfg.differential) ? ext.channels.value(cfg.rxChB) : QVector<double>();
    const double rate = ext.sampleRate;
    const double baseMs = ext.baseTimeMs;

    m_windowWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::computePool(),
                                                [cfg, rate, baseMs, chA, chB, rxA, rxB]() {
        return SerialDecoder::decodeBuffer(cfg, rate, baseMs, chA, chB, rxA, rxB);
    }));
}

void ProtocolDecodeController::runSpiWindowDecode()
{
    if (!m_spiConfig.enabled) return;
    if (m_spiWindowInFlight) {
        m_spiWindowPending = true;
        return;
    }

    WaveformModel *model = m_host.currentModel ? m_host.currentModel() : nullptr;
    PlotArea *area = m_host.currentPlotArea ? m_host.currentPlotArea() : nullptr;
    WaveformWidget *plot = area ? area->activeWidget() : nullptr;
    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    ProtocolPanel *pp = m_host.currentProtocolPanel ? m_host.currentProtocolPanel() : nullptr;
    if (!model || !plot || !pp) return;

    const bool isLive = m_host.liveModel ? (model == m_host.liveModel()) : true;
    const int side = isLive ? 0 : 1;
    const SpiDecoderConfig cfg = m_spiConfig;
    const SpiDecodeParamKey paramKey = SpiDecodeParamKey::fromConfig(cfg);

    if (!cfg.isChannelConfigValid(model->numChannels()) || cfg.wordBits < 4 || cfg.wordBits > 32) {
        SpiDecodeResult empty;
        pushSpiResultToSide(side, cfg, empty, ++m_nextResultGenId, true);
        if (dock) dock->setSpiSignalInfo(0.0, 0.0, 0.0);
        return;
    }

    // 分段接收未完时若前轮已有非空解码结果，先冻结显示等待整帧传完
    if (!plot->isRecordReplay() &&
        model->capturePreview().received > 0 &&
        model->capturePreview().received < model->capturePreview().points &&
        pp->spiResult().hasAnyWords()) {
        return;
    }

    // 级联缓存 1：SMB 长记录正在后台流式全记录解码或已钉住全记录结果
    if (plot->isRecordReplay()) {
        if (const auto rec = plot->replayRecordShared()) {
            const auto fp = recordSpiChannelFingerprints(model, rec.get(), cfg);
            if (m_activeFullJob.running &&
                m_activeFullJob.bus == ProtocolBusKind::Spi &&
                m_activeFullJob.directory == rec->info.directory &&
                m_activeFullJob.recordId == rec->info.recordId &&
                m_activeFullJob.round == rec->round &&
                m_activeFullJob.spiParamKey == paramKey &&
                m_activeFullJob.chScaleFingerprints == fp) {
                return;
            }
            if (m_spiPinnedRecord.valid &&
                m_spiPinnedRecord.directory == rec->info.directory &&
                m_spiPinnedRecord.recordId == rec->info.recordId &&
                m_spiPinnedRecord.round == rec->round &&
                m_spiPinnedRecord.totalPoints == rec->totalPoints &&
                fuzzyEq(m_spiPinnedRecord.triggerMs, plot->recordTriggerMs()) &&
                m_spiPinnedRecord.paramKey == paramKey &&
                m_spiPinnedRecord.chScaleFingerprints == fp) {
                ++m_cacheHits;
                ++m_windowRev;
                if (dock) {
                    dock->setSpiSignalInfo(m_spiPinnedRecord.result.sampleRate,
                                           m_spiPinnedRecord.result.measuredSclkHz,
                                           m_spiPinnedRecord.result.samplesPerSclk);
                }
                pushSpiResultToSide(side, cfg, m_spiPinnedRecord.result, m_spiPinnedRecord.generationId, false);
                return;
            }
            // 级联缓存 1B：自动检测本地 .wddec 持久化缓存（跨记录切换 / 重启软件均 0 ms 秒开）
            std::array<SpiDecoder::ChannelScaling, 32> scaling{};
            for (int ch = 0; ch < 32; ++ch) {
                const auto &cd = model->channel(ch);
                const double probe = cd.probe > 0 ? cd.probe : 1.0;
                scaling[ch].scale = rec->info.channelScaleVPerLsb(ch) * probe;
                scaling[ch].offset = rec->info.channelOffsetV(ch) * probe;
                scaling[ch].inverted = cd.inverted;
                scaling[ch].grounded = (cd.coupling == CouplingMode::GND);
            }
            const QString diskKey = SmbProtocolEngine::computeSpiCacheKey(*rec, cfg, scaling);
            if (!m_knownDiskCacheMissKeys.contains(diskKey)) {
                SpiDecodeResult cachedRes;
                if (SmbProtocolEngine::tryOpenCachedSpi(*rec, cfg, scaling, plot->recordTriggerMs(), cachedRes)) {
                    ++m_cacheHits;
                    ++m_windowRev;
                    m_spiPinnedRecord.valid = true;
                    m_spiPinnedRecord.directory = rec->info.directory;
                    m_spiPinnedRecord.recordId = rec->info.recordId;
                    m_spiPinnedRecord.round = rec->round;
                    m_spiPinnedRecord.totalPoints = rec->totalPoints;
                    m_spiPinnedRecord.triggerMs = plot->recordTriggerMs();
                    m_spiPinnedRecord.paramKey = paramKey;
                    m_spiPinnedRecord.chScaleFingerprints = fp;
                    m_spiPinnedRecord.result = cachedRes;
                    m_spiPinnedRecord.generationId = ++m_nextResultGenId;
                    if (dock) {
                        dock->setSpiSignalInfo(cachedRes.sampleRate,
                                               cachedRes.measuredSclkHz,
                                               cachedRes.samplesPerSclk);
                        dock->setFullDecodeProgress(
                            false, 100,
                            QStringLiteral("已自动复用历史解析缓存：%1 笔事务 / %2 字（0 ms 秒开）")
                                .arg(cachedRes.transactionCount()).arg(cachedRes.wordCount()));
                    }
                    pushSpiResultToSide(side, cfg, cachedRes, m_spiPinnedRecord.generationId, true);
                    return;
                }
                if (m_knownDiskCacheMissKeys.size() > 256)
                    m_knownDiskCacheMissKeys.clear();
                m_knownDiskCacheMissKeys.insert(diskKey);
            }
        }
    }

    const auto chFp = modelSpiChannelFingerprints(model, cfg);
    const int procMode = int(model->acqProcessMode());

    // 级联缓存 2A：整段静态捕获/离线文件已全量解码
    SpiWindowCacheEntry &cache = m_spiWindowCache[side];
    if (cache.valid &&
        cache.fullStaticBuffer &&
        !plot->isRecordReplay() &&
        !model->capturePreview().received &&
        cache.modelPtr == model &&
        cache.dataVersion == model->dataVersion() &&
        cache.paramKey == paramKey &&
        cache.chScaleFingerprints == chFp &&
        cache.acqProcessMode == procMode) {
        ++m_cacheHits;
        ++m_windowRev;
        if (dock) {
            dock->setSpiSignalInfo(cache.result.sampleRate,
                                   cache.result.measuredSclkHz,
                                   cache.result.samplesPerSclk);
        }
        pushSpiResultToSide(side, cfg, cache.result, cache.generationId, false);
        return;
    }

    // 级联缓存 2A-Miss：静态定长捕获或离线文件全缓冲分块流式解码
    if (!plot->isRecordReplay() && !model->capturePreview().received) {
        const auto &completed = model->completedCapture();
        const bool hasCompleted = (completed.received > 0 && completed.sampleRate > 0);
        auto validCh = [model](int ch) { return ch >= 0 && ch < model->numChannels(); };
        auto isStaticCh = [&](int ch) -> bool {
            if (!validCh(ch)) return false;
            const auto &cd = model->channelInfo(ch);
            if (hasCompleted)
                return (completed.mask & (1u << ch)) != 0 && !cd.samples.isEmpty();
            return (cd.offlineData || !cd.ring) && !cd.samples.isEmpty();
        };
        const bool sclkStatic = isStaticCh(cfg.sclkCh);
        const bool mosiAvail = cfg.hasMosi() && isStaticCh(cfg.mosiCh);
        const bool misoAvail = cfg.hasMiso() && isStaticCh(cfg.misoCh);
        const bool csAvail = cfg.hasCs() && isStaticCh(cfg.csCh);
        const double rate = hasCompleted ? completed.sampleRate : model->channelInfo(cfg.sclkCh).sampleRate;

        if (sclkStatic && (mosiAvail || misoAvail) && rate > 0.0) {
            auto chPts = [&](int ch) -> int {
                const int s = model->channelInfo(ch).samples.size();
                return hasCompleted ? qMin(s, completed.points) : s;
            };
            int totalPts = chPts(cfg.sclkCh);
            if (mosiAvail) totalPts = qMin(totalPts, chPts(cfg.mosiCh));
            if (misoAvail) totalPts = qMin(totalPts, chPts(cfg.misoCh));
            if (csAvail) totalPts = qMin(totalPts, chPts(cfg.csCh));

            if (totalPts >= 8) {
                const double baseTimeMs = hasCompleted
                    ? (-completed.triggerPointExact * 1000.0 / rate)
                    : (model->captureEndMs() - double(totalPts) * 1000.0 / rate);

                ++m_cacheMisses;
                m_spiWindowInFlight = true;
                m_spiWindowPending = false;
                const quint64 rev = ++m_windowRev;
                m_spiInFlightChFp = chFp;
                m_spiInFlightAcqMode = procMode;

                m_spiWindowWatcher.setProperty("rev", QVariant::fromValue(rev));
                m_spiWindowWatcher.setProperty("live", isLive);
                m_spiWindowWatcher.setProperty("cfg", QVariant::fromValue(cfg));
                m_spiWindowWatcher.setProperty("modelPtr", QVariant::fromValue(quint64(reinterpret_cast<quintptr>(model))));
                m_spiWindowWatcher.setProperty("dataVersion", QVariant::fromValue(model->dataVersion()));
                m_spiWindowWatcher.setProperty("fullStatic", true);
                m_spiWindowWatcher.setProperty("isRecordReplay", false);
                m_spiWindowWatcher.setProperty("recPtr", QVariant::fromValue(quint64(0)));
                m_spiWindowWatcher.setProperty("firstPoint", QVariant::fromValue(quint64(0)));
                m_spiWindowWatcher.setProperty("endPoint", QVariant::fromValue(quint64(totalPts)));
                m_spiWindowWatcher.setProperty("baseTimeMs", baseTimeMs);
                m_spiWindowWatcher.setProperty("sampleRate", rate);

                QVector<double> procSclk, procMosi, procMiso, procCs;
                bool useProc = false;
                if (model->acqProcessMode() != AcqProcessMode::Sample) {
                    auto fetchProc = [&](int ch, QVector<double> &dst) -> bool {
                        if (!model->getProcessedSeries(ch, dst) || dst.size() < totalPts) {
                            dst.clear();
                            return false;
                        }
                        if (dst.size() > totalPts) dst.resize(totalPts);
                        return true;
                    };
                    useProc = fetchProc(cfg.sclkCh, procSclk);
                    if (useProc && mosiAvail && !fetchProc(cfg.mosiCh, procMosi)) procMosi.clear();
                    if (useProc && misoAvail && !fetchProc(cfg.misoCh, procMiso)) procMiso.clear();
                    if (useProc && csAvail && !fetchProc(cfg.csCh, procCs)) procCs.clear();
                    if (useProc && procMosi.isEmpty() && procMiso.isEmpty())
                        useProc = false;
                }

                if (useProc) {
                    m_spiWindowWatcher.setFuture(QtConcurrent::run(
                        ScopeThreadPools::computePool(),
                        [cfg, rate, baseTimeMs, procSclk, procMosi, procMiso, procCs]() {
                            return SpiDecoder::decodeBuffer(cfg, rate, baseTimeMs,
                                                            procSclk, procMosi, procMiso, procCs);
                        }));
                } else {
                    const SpiDecoder::RawChannelInput rawSclk =
                        makeRawChannelInput(model, cfg.sclkCh, totalPts, hasCompleted, rate);
                    SpiDecoder::RawChannelInput rawMosi, rawMiso, rawCs;
                    if (mosiAvail) rawMosi = makeRawChannelInput(model, cfg.mosiCh, totalPts, hasCompleted, rate);
                    if (misoAvail) rawMiso = makeRawChannelInput(model, cfg.misoCh, totalPts, hasCompleted, rate);
                    if (csAvail) rawCs = makeRawChannelInput(model, cfg.csCh, totalPts, hasCompleted, rate);

                    m_spiWindowWatcher.setFuture(QtConcurrent::run(
                        ScopeThreadPools::computePool(),
                        [cfg, rate, baseTimeMs, rawSclk, rawMosi, rawMiso, rawCs]() {
                            return SpiDecoder::decodeRawCapture(cfg, rate, baseTimeMs,
                                                                rawSclk, rawMosi, rawMiso, rawCs);
                        }));
                }
                return;
            }
        }
    }

    // 视窗提取分支：SPI 不依赖波特率，按当前视窗样本数自适应预留前导余量以追溯左边缘跨窗 CS 事务
    double estRate = model->channelInfo(cfg.sclkCh).sampleRate;
    if (estRate <= 0.0 && plot->isRecordReplay()) {
        if (const auto rec = plot->replayRecordShared())
            estRate = double(rec->info.sampleRate);
    }
    if (estRate <= 0.0)
        estRate = 1000000.0;
    const double visiblePts = plot->timeScaleMs() * 10.0 * estRate / 1000.0;
    const double rawPad = std::ceil(qMax(0.0, visiblePts) / 6.0);
    const int padSamples = (rawPad >= 65536.0) ? 65536 : qBound(64, int(rawPad), 65536);

    const QList<int> reqChs = requiredSpiChannels(cfg);
    WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(model, plot, reqChs, padSamples, 1048576, true);
    if (!ext.ok && !ext.overviewTooCoarse) {
        QList<QList<int>> fallbacks;
        if (cfg.hasMosi() && cfg.hasMiso()) {
            if (cfg.hasCs()) {
                fallbacks.append(QList<int>{cfg.sclkCh, cfg.mosiCh, cfg.csCh});
                fallbacks.append(QList<int>{cfg.sclkCh, cfg.misoCh, cfg.csCh});
            }
            fallbacks.append(QList<int>{cfg.sclkCh, cfg.mosiCh});
            fallbacks.append(QList<int>{cfg.sclkCh, cfg.misoCh});
        } else if (cfg.hasCs()) {
            QList<int> noCs{cfg.sclkCh};
            if (cfg.hasMosi()) noCs.append(cfg.mosiCh);
            if (cfg.hasMiso() && !noCs.contains(cfg.misoCh)) noCs.append(cfg.misoCh);
            fallbacks.append(noCs);
        }
        for (int i = 0; i < fallbacks.size(); ++i) {
            const WaveDataView::ChannelWindow alt =
                WaveDataView::extractChannels(model, plot, fallbacks.at(i), padSamples, 1048576, true);
            if (alt.ok || alt.overviewTooCoarse) {
                ext = alt;
                break;
            }
        }
    }

    if (ext.overviewTooCoarse) {
        SpiDecodeResult res;
        res.valid = true;
        res.overviewTooCoarse = true;
        res.sampleRate = ext.sampleRate;
        res.summaryNote = QStringLiteral("概览降采样区间，未解码");
        if (dock) dock->setSpiSignalInfo(ext.sampleRate, 0.0, 0.0);
        pushSpiResultToSide(side, cfg, res, ++m_nextResultGenId, true);
        return;
    }
    if (!ext.ok) {
        if (model->capturePreview().received > 0 &&
            model->capturePreview().received < model->capturePreview().points) {
            return;
        }
        SpiDecodeResult res;
        res.sampleRate = ext.sampleRate;
        if (dock) dock->setSpiSignalInfo(ext.sampleRate, 0.0, 0.0);
        pushSpiResultToSide(side, cfg, res, ++m_nextResultGenId, true);
        return;
    }

    // 级联缓存 2B：窗口切片未发生变化
    if (cache.valid &&
        cache.modelPtr == model &&
        cache.dataVersion == model->dataVersion() &&
        cache.isRecordReplay == ext.isRecordReplay &&
        cache.recPtr == plot->replayRecord() &&
        cache.firstPoint == ext.firstPoint &&
        cache.endPoint == ext.endPoint &&
        fuzzyEq(cache.baseTimeMs, ext.baseTimeMs) &&
        fuzzyEq(cache.sampleRate, ext.sampleRate) &&
        cache.paramKey == paramKey &&
        cache.chScaleFingerprints == chFp &&
        cache.acqProcessMode == procMode) {
        ++m_cacheHits;
        ++m_windowRev;
        if (dock) {
            dock->setSpiSignalInfo(cache.result.sampleRate,
                                   cache.result.measuredSclkHz,
                                   cache.result.samplesPerSclk);
        }
        pushSpiResultToSide(side, cfg, cache.result, cache.generationId, false);
        return;
    }

    ++m_cacheMisses;
    m_spiWindowInFlight = true;
    m_spiWindowPending = false;
    const quint64 rev = ++m_windowRev;
    m_spiInFlightChFp = chFp;
    m_spiInFlightAcqMode = procMode;

    m_spiWindowWatcher.setProperty("rev", QVariant::fromValue(rev));
    m_spiWindowWatcher.setProperty("live", isLive);
    m_spiWindowWatcher.setProperty("cfg", QVariant::fromValue(cfg));
    m_spiWindowWatcher.setProperty("modelPtr", QVariant::fromValue(quint64(reinterpret_cast<quintptr>(model))));
    m_spiWindowWatcher.setProperty("dataVersion", QVariant::fromValue(model->dataVersion()));
    m_spiWindowWatcher.setProperty("fullStatic", ext.fullStaticBuffer);
    m_spiWindowWatcher.setProperty("isRecordReplay", ext.isRecordReplay);
    m_spiWindowWatcher.setProperty("recPtr", QVariant::fromValue(quint64(reinterpret_cast<quintptr>(plot->replayRecord()))));
    m_spiWindowWatcher.setProperty("firstPoint", QVariant::fromValue(ext.firstPoint));
    m_spiWindowWatcher.setProperty("endPoint", QVariant::fromValue(ext.endPoint));
    m_spiWindowWatcher.setProperty("baseTimeMs", ext.baseTimeMs);
    m_spiWindowWatcher.setProperty("sampleRate", ext.sampleRate);

    const QVector<double> sclk = ext.channels.value(cfg.sclkCh);
    const QVector<double> mosi = cfg.hasMosi() ? ext.channels.value(cfg.mosiCh) : QVector<double>();
    const QVector<double> miso = cfg.hasMiso() ? ext.channels.value(cfg.misoCh) : QVector<double>();
    const QVector<double> cs = cfg.hasCs() ? ext.channels.value(cfg.csCh) : QVector<double>();
    const double rate = ext.sampleRate;
    const double baseMs = ext.baseTimeMs;

    m_spiWindowWatcher.setFuture(QtConcurrent::run(
        ScopeThreadPools::computePool(),
        [cfg, rate, baseMs, sclk, mosi, miso, cs]() {
            return SpiDecoder::decodeBuffer(cfg, rate, baseMs, sclk, mosi, miso, cs);
        }));
}

void ProtocolDecodeController::handleAutoThreshold()
{
    WaveformModel *model = m_host.currentModel ? m_host.currentModel() : nullptr;
    PlotArea *area = m_host.currentPlotArea ? m_host.currentPlotArea() : nullptr;
    WaveformWidget *plot = area ? area->activeWidget() : nullptr;
    if (!model || !plot) return;

    if (isGenericBusKind(m_activeBus)) {
        auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
        if (m_activeBus == ProtocolBusKind::I2c) {
            const WaveDataView::ChannelWindow ext =
                WaveDataView::extractChannels(model, plot, {m_i2cConfig.sclCh, m_i2cConfig.sdaCh}, 64, 262144, true);
            if (!ext.ok) {
                emit statusMessage(QStringLiteral("当前窗口无足够 I²C 波形用于自动计算阈值"), 3000);
                return;
            }
            double h1 = m_i2cConfig.hysteresisV, h2 = m_i2cConfig.hysteresisV;
            m_i2cConfig.sclThreshV = SerialDecoder::estimateThreshold(ext.channels.value(m_i2cConfig.sclCh), &h1);
            m_i2cConfig.sdaThreshV = SerialDecoder::estimateThreshold(ext.channels.value(m_i2cConfig.sdaCh), &h2);
            m_i2cConfig.hysteresisV = qMin(h1, h2);
            if (dock) dock->syncI2cUi(m_i2cConfig);
            emit statusMessage(QStringLiteral("已自动设置 I²C 阈值：SCL=%1V, SDA=%2V")
                .arg(m_i2cConfig.sclThreshV, 0, 'f', 2).arg(m_i2cConfig.sdaThreshV, 0, 'f', 2), 3500);
            if (m_i2cConfig.enabled) scheduleDecode();
            return;
        }
        if (m_activeBus == ProtocolBusKind::Can) {
            QList<int> chs{m_canConfig.chA};
            if (m_canConfig.differential) chs.append(m_canConfig.chB);
            const WaveDataView::ChannelWindow ext =
                WaveDataView::extractChannels(model, plot, chs, 64, 262144, true);
            QVector<double> sig = ext.channels.value(m_canConfig.chA);
            if (ext.ok && m_canConfig.differential) {
                const auto sb = ext.channels.value(m_canConfig.chB);
                for (int i = 0; i < qMin(sig.size(), sb.size()); ++i) sig[i] -= sb.at(i);
            }
            if (!ext.ok || sig.size() < 64) {
                emit statusMessage(QStringLiteral("当前窗口无足够 CAN 波形用于自动计算阈值"), 3000);
                return;
            }
            double h = m_canConfig.hysteresisV;
            m_canConfig.thresholdV = SerialDecoder::estimateThreshold(sig, &h);
            m_canConfig.hysteresisV = h;
            if (dock) dock->syncCanUi(m_canConfig);
            emit statusMessage(QStringLiteral("已自动设置 CAN 阈值：%1 V").arg(m_canConfig.thresholdV, 0, 'f', 3), 3500);
            if (m_canConfig.enabled) scheduleDecode();
            return;
        }
        const bool is429 = (m_activeBus == ProtocolBusKind::Arinc429);
        const bool diff = is429 ? m_arinc429Config.differential : m_mil1553Config.differential;
        const int cA = is429 ? m_arinc429Config.chA : m_mil1553Config.chA;
        const int cB = is429 ? m_arinc429Config.chB : m_mil1553Config.chB;
        QList<int> chs{cA};
        if (diff) chs.append(cB);
        const WaveDataView::ChannelWindow ext =
            WaveDataView::extractChannels(model, plot, chs, 64, 262144, true);
        QVector<double> sig = ext.channels.value(cA);
        if (ext.ok && diff) {
            const auto sb = ext.channels.value(cB);
            for (int i = 0; i < qMin(sig.size(), sb.size()); ++i) sig[i] -= sb.at(i);
        }
        if (!ext.ok || sig.size() < 64) {
            emit statusMessage(QStringLiteral("当前窗口无足够双极性波形用于自动计算阈值"), 3000);
            return;
        }
        double vmin = sig.first(), vmax = sig.first();
        for (double v : sig) { vmin = qMin(vmin, v); vmax = qMax(vmax, v); }
        const double hi = qMax(0.2, vmax * 0.40);
        const double lo = qMin(-0.2, vmin * 0.40);
        const double h = qBound(0.05, (hi - lo) * 0.08, 1.0);
        if (is429) {
            m_arinc429Config.highThreshV = hi;
            m_arinc429Config.lowThreshV = lo;
            m_arinc429Config.hysteresisV = h;
            if (dock) dock->syncArinc429Ui(m_arinc429Config);
            if (m_arinc429Config.enabled) scheduleDecode();
        } else {
            m_mil1553Config.highThreshV = hi;
            m_mil1553Config.lowThreshV = lo;
            m_mil1553Config.hysteresisV = h;
            if (dock) dock->syncMil1553Ui(m_mil1553Config);
            if (m_mil1553Config.enabled) scheduleDecode();
        }
        emit statusMessage(QStringLiteral("已自动设置双极性阈值：+%1V / %2V").arg(hi, 0, 'f', 2).arg(lo, 0, 'f', 2), 3500);
        return;
    }

    if (m_activeBus == ProtocolBusKind::Spi) {
        if (!m_spiConfig.perChannelThreshold) {
            QVector<double> sig;
            if (!extractSpiChannelSignal(model, plot, m_spiConfig.sclkCh, sig)) {
                emit statusMessage(QStringLiteral("当前窗口无足够 SCLK 波形用于自动计算阈值"), 3000);
                return;
            }
            double hyst = m_spiConfig.hysteresisV;
            const double thr = SpiDecoder::estimateThreshold(sig, &hyst);
            m_spiConfig.thresholdV = thr;
            m_spiConfig.hysteresisV = hyst;
            if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
                dock->syncSpiUi(m_spiConfig);
            emit statusMessage(QStringLiteral("已自动设置 SPI 阈值：%1 V（迟滞 %2 V）")
                                   .arg(thr, 0, 'f', 3).arg(hyst, 0, 'f', 3), 3500);
            if (m_spiConfig.enabled) scheduleDecode();
            return;
        }

        struct ChannelThreshTarget {
            const char *label;
            int ch;
            bool active;
            double *targetThresh;
        };
        const ChannelThreshTarget targets[4] = {
            {"SCLK", m_spiConfig.sclkCh, m_spiConfig.sclkCh >= 0, &m_spiConfig.sclkThreshV},
            {"MOSI", m_spiConfig.mosiCh, m_spiConfig.hasMosi(), &m_spiConfig.mosiThreshV},
            {"MISO", m_spiConfig.misoCh, m_spiConfig.hasMiso(), &m_spiConfig.misoThreshV},
            {"CS",   m_spiConfig.csCh,   m_spiConfig.hasCs(),   &m_spiConfig.csThreshV},
        };

        bool anyUpdated = false;
        double sclkHyst = -1.0;
        double minHyst = -1.0;
        QStringList summaryParts;
        for (int i = 0; i < 4; ++i) {
            const ChannelThreshTarget &t = targets[i];
            if (!t.active) continue;
            QVector<double> sig;
            if (!extractSpiChannelSignal(model, plot, t.ch, sig)) continue;
            double chHyst = m_spiConfig.hysteresisV;
            const double chThr = SpiDecoder::estimateThreshold(sig, &chHyst);
            *(t.targetThresh) = chThr;
            if (i == 0)
                sclkHyst = chHyst;
            if (chHyst > 0.0 && (minHyst < 0.0 || chHyst < minHyst))
                minHyst = chHyst;
            anyUpdated = true;
            summaryParts << QStringLiteral("%1 %2V").arg(QLatin1String(t.label)).arg(chThr, 0, 'f', 3);
        }
        if (!anyUpdated) {
            emit statusMessage(QStringLiteral("当前窗口无足够波形用于自动计算 SPI 各通道阈值"), 3000);
            return;
        }
        if (sclkHyst > 0.0)
            m_spiConfig.hysteresisV = sclkHyst;
        else if (minHyst > 0.0)
            m_spiConfig.hysteresisV = minHyst;

        if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
            dock->syncSpiUi(m_spiConfig);
        emit statusMessage(QStringLiteral("已自动设置 SPI 独立阈值：%1（迟滞 %2 V）")
                               .arg(summaryParts.join(QStringLiteral("，")))
                               .arg(m_spiConfig.hysteresisV, 0, 'f', 3), 4000);
        if (m_spiConfig.enabled) scheduleDecode();
        return;
    }

    const SerialDecoderConfig cfg = m_config;
    QList<int> reqChs{cfg.chA};
    if (cfg.differential) reqChs.append(cfg.chB);
    const WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(model, plot, reqChs, 64, 262144, true);
    QVector<double> sig = ext.channels.value(cfg.chA);
    if (ext.ok && cfg.differential) {
        const QVector<double> sigB = ext.channels.value(cfg.chB);
        if (sigB.size() == sig.size()) {
            for (int i = 0; i < sig.size(); ++i)
                sig[i] -= sigB.at(i);
        }
    }
    if (!ext.ok || sig.size() < 64) {
        double fallbackRate = 0.0;
        if (!extractContiguousFallbackSignal(model, cfg, sig, &fallbackRate)) {
            emit statusMessage(QStringLiteral("当前窗口无足够波形用于自动计算阈值"), 3000);
            return;
        }
    }

    double hyst = cfg.hysteresisV;
    const double thr = SerialDecoder::estimateThreshold(sig, &hyst);
    m_config.thresholdV = thr;
    m_config.hysteresisV = hyst;
    if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
        dock->syncSerialUi(m_config);
    emit statusMessage(QStringLiteral("已自动设置阈值：%1 V（迟滞 %2 V）")
                           .arg(thr, 0, 'f', 3).arg(hyst, 0, 'f', 3), 3500);
    if (m_config.enabled) scheduleDecode();
}

void ProtocolDecodeController::handleAutoBaud()
{
    if (m_activeBus != ProtocolBusKind::Serial) return;
    WaveformModel *model = m_host.currentModel ? m_host.currentModel() : nullptr;
    PlotArea *area = m_host.currentPlotArea ? m_host.currentPlotArea() : nullptr;
    WaveformWidget *plot = area ? area->activeWidget() : nullptr;
    if (!model || !plot) return;

    const SerialDecoderConfig cfg = m_config;
    QList<int> reqChs{cfg.chA};
    if (cfg.differential) reqChs.append(cfg.chB);
    const WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(model, plot, reqChs, 64, 262144, true);
    QVector<double> sig = ext.channels.value(cfg.chA);
    double sampleRate = ext.sampleRate;
    if (ext.ok && cfg.differential) {
        const QVector<double> sigB = ext.channels.value(cfg.chB);
        if (sigB.size() == sig.size()) {
            for (int i = 0; i < sig.size(); ++i)
                sig[i] -= sigB.at(i);
        }
    }

    double rawBaud = 0.0;
    int baud = (ext.ok && sig.size() >= 64 && sampleRate > 0.0)
        ? SerialDecoder::estimateBaudRate(sig, sampleRate, cfg.thresholdV, cfg.hysteresisV,
                                          cfg.invertLogic, &rawBaud)
        : 0;
    if (baud <= 0) {
        QVector<double> fullSig;
        double fullRate = 0.0;
        if (extractContiguousFallbackSignal(model, cfg, fullSig, &fullRate)) {
            sampleRate = fullRate;
            baud = SerialDecoder::estimateBaudRate(fullSig, sampleRate, cfg.thresholdV, cfg.hysteresisV,
                                                   cfg.invertLogic, &rawBaud);
        }
    }
    if (baud <= 0) {
        emit statusMessage(QStringLiteral("未检测到有效串行位宽（请检查阈值或放大波形）"), 3500);
        return;
    }
    m_config.baudRate = baud;
    if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr) {
        dock->syncSerialUi(m_config);
        dock->setSerialOversampleInfo(sampleRate, baud);
    }
    emit statusMessage(QStringLiteral("已自动探测波特率：%1 bps（实测约 %2 bps）")
                           .arg(baud).arg(qRound(rawBaud)), 3500);
    if (m_config.enabled) scheduleDecode();
}

void ProtocolDecodeController::startFullRecordDecode(bool forceReparse)
{
    PlotArea *rpArea = m_host.replayPlotArea ? m_host.replayPlotArea() : nullptr;
    WaveformModel *rpModel = m_host.replayModel ? m_host.replayModel() : nullptr;
    ProtocolDockWidget *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr;
    WaveformWidget *plot = rpArea ? rpArea->activeWidget() : nullptr;
    if (!plot || !plot->isRecordReplay() || !rpModel) {
        emit statusMessage(QStringLiteral("请先打开设备长记录文件后再执行全记录解码"), 3000);
        return;
    }
    const auto rec = plot->replayRecordShared();
    if (!rec || rec->info.sampleRate == 0) {
        emit statusMessage(QStringLiteral("当前记录未加载就绪"), 3000);
        return;
    }

    if (m_activeBus == ProtocolBusKind::Spi && !m_spiConfig.isChannelConfigValid(32)) {
        emit statusMessage(QStringLiteral("请先配置有效的 SPI 通道映射后再执行全记录解码"), 3000);
        return;
    }
    if (isGenericBusKind(m_activeBus) && !currentGenericBusFullConfig().isValid(32)) {
        emit statusMessage(QStringLiteral("请先配置有效的 %1 通道映射后再执行全记录解码")
                               .arg(BusProtocolDecoders::busDisplayName(m_activeBus)), 3000);
        return;
    }

    // 绝不在 GUI 线程 waitForFinished()：通过原子取消令牌 + 单调 jobId 毫秒级无缝切换新任务
    if (m_activeFullJob.cancel)
        m_activeFullJob.cancel->store(true, std::memory_order_relaxed);
    const quint64 jobId = ++m_fullJobId;
    m_debounceTimer.stop();
    m_windowPending = false;
    m_spiWindowPending = false;
    m_busWindowPending = false;
    ++m_windowRev;
    m_knownDiskCacheMissKeys.clear();

    if (forceReparse) {
        // 强制重解前先释放旧的外存句柄，确保 Windows 下直接覆写 .wddec 文件无冲突
        if (isGenericBusKind(m_activeBus)) {
            m_busPinnedRecord = {};
            BusDecodeResult empty;
            empty.bus = m_activeBus;
            pushGenericBusResultToSide(1, m_activeBus, true, empty);
        } else if (m_activeBus == ProtocolBusKind::Spi) {
            m_spiPinnedRecord = {};
            SpiDecodeResult empty;
            pushSpiResultToSide(1, m_spiConfig, empty, ++m_nextResultGenId, true);
        } else {
            m_pinnedRecord = {};
            SerialDecodeResult empty;
            pushResultToSide(1, m_config, empty, ++m_nextResultGenId, true);
        }
    }

    const double trigMs = plot->recordTriggerMs();
    auto cancelFlag = std::make_shared<std::atomic_bool>(false);
    QPointer<ProtocolDecodeController> self(this);

    auto formatEtaText = [](const SerialDecoder::FullDecodeProgressInfo &info) -> QString {
        QString txt = info.stageText;
        if (info.etaSeconds >= 0.5) {
            if (info.etaSeconds >= 60.0) {
                const int mins = int(info.etaSeconds) / 60;
                const int secs = int(info.etaSeconds) % 60;
                txt += QStringLiteral(" · 剩余约 %1m%2s").arg(mins).arg(secs, 2, 10, QLatin1Char('0'));
            } else {
                txt += QStringLiteral(" · 剩余约 %1s").arg(info.etaSeconds, 0, 'f', 0);
            }
        }
        return txt;
    };

    if (isGenericBusKind(m_activeBus)) {
        const ProtocolBusKind bus = m_activeBus;
        GenericBusFullConfig fullCfg = currentGenericBusFullConfig();
        fullCfg.bus = bus;
        fullCfg.i2c.enabled = (bus == ProtocolBusKind::I2c);
        fullCfg.can.enabled = (bus == ProtocolBusKind::Can);
        fullCfg.a429.enabled = (bus == ProtocolBusKind::Arinc429);
        fullCfg.m1553.enabled = (bus == ProtocolBusKind::Mil1553);

        std::array<SerialDecoder::ChannelScaling, 32> scaling{};
        for (int ch = 0; ch < 32; ++ch) {
            const auto &cd = rpModel->channel(ch);
            const double probe = cd.probe > 0 ? cd.probe : 1.0;
            scaling[ch].scale = rec->info.channelScaleVPerLsb(ch) * probe;
            scaling[ch].offset = rec->info.channelOffsetV(ch) * probe;
            scaling[ch].inverted = cd.inverted;
            scaling[ch].grounded = (cd.coupling == CouplingMode::GND);
        }
        const QString diskKey = SmbProtocolEngine::computeGenericBusCacheKey(*rec, fullCfg, scaling);

        m_activeFullJob = ActiveFullJob{};
        m_activeFullJob.running = true;
        m_activeFullJob.bus = bus;
        m_activeFullJob.jobId = jobId;
        m_activeFullJob.directory = rec->info.directory;
        m_activeFullJob.recordId = rec->info.recordId;
        m_activeFullJob.round = rec->round;
        m_activeFullJob.totalPoints = rec->totalPoints;
        m_activeFullJob.triggerMs = trigMs;
        m_activeFullJob.record = rec;
        m_activeFullJob.cancel = cancelFlag;
        m_activeFullJob.busCfg = fullCfg;
        m_activeFullJob.busCacheKey = diskKey;
        m_activeFullJob.streamingGenId = ++m_nextResultGenId;

        if (dock) {
            dock->setFullDecodeProgress(
                true, 0,
                QStringLiteral("正在准备全记录 %1 解码...").arg(BusProtocolDecoders::busDisplayName(bus)));
        }

        QtConcurrent::run(ScopeThreadPools::protocolDecodePool(),
                          [self, jobId, rec, bus, fullCfg, scaling, trigMs, cancelFlag, formatEtaText, forceReparse]() {
            const BusDecodeResult res = SmbProtocolEngine::decodeGenericBusRecording(
                *rec, fullCfg, scaling, trigMs, cancelFlag.get(),
                [self, jobId, bus, formatEtaText](const SerialDecoder::FullDecodeProgressInfo &info) {
                    if (!self) return;
                    const QString rich = formatEtaText(info);
                    QMetaObject::invokeMethod(self, [self, jobId, bus, info, rich]() {
                        if (!self || !self->m_activeFullJob.running || self->m_activeFullJob.jobId != jobId)
                            return;
                        if (auto *d = self->m_host.protocolDockWidget ? self->m_host.protocolDockWidget() : nullptr)
                            d->setFullDecodeProgress(true, info.percent, rich);
                        if (self->m_activeBus == bus) {
                            if (auto *pp = self->m_host.replayProtocolPanel ? self->m_host.replayProtocolPanel() : nullptr)
                                pp->refreshStreamingProgress(QStringLiteral("后台解码中 %1%").arg(info.percent));
                            if (auto *area = self->m_host.replayPlotArea ? self->m_host.replayPlotArea() : nullptr) {
                                for (auto *w : area->widgets())
                                    if (w) w->update();
                            }
                        }
                    }, Qt::QueuedConnection);
                },
                [self, jobId, bus](const std::shared_ptr<const BusDecodeStore> &store) {
                    if (!self || !store) return;
                    QMetaObject::invokeMethod(self, [self, jobId, bus, store]() {
                        if (!self || !self->m_activeFullJob.running || self->m_activeFullJob.jobId != jobId)
                            return;
                        BusDecodeResult liveRes;
                        liveRes.valid = true;
                        liveRes.partial = true;
                        liveRes.bus = bus;
                        liveRes.sampleRate = store->sampleRate();
                        liveRes.summaryNote = QStringLiteral("后台流式解码中...");
                        liveRes.store = store;
                        if (self->m_activeBus == bus)
                            self->pushGenericBusResultToSide(1, bus, true, liveRes);
                    }, Qt::QueuedConnection);
                },
                true, forceReparse);

            if (!self) return;
            QMetaObject::invokeMethod(self, [self, jobId, bus, res, cancelFlag]() {
                if (!self || self->m_activeFullJob.jobId != jobId) return;
                self->m_knownDiskCacheMissKeys.clear();
                const ActiveFullJob doneJob = self->m_activeFullJob;
                self->m_activeFullJob.running = false;
                self->m_activeFullJob.record.reset();

                const bool cancelled = cancelFlag && cancelFlag->load(std::memory_order_relaxed);
                ProtocolDockWidget *d = self->m_host.protocolDockWidget ? self->m_host.protocolDockWidget() : nullptr;

                if (cancelled && !res.hasAnyFrames()) {
                    if (d) d->setFullDecodeProgress(false, 0, QStringLiteral("全记录解码已取消"));
                    return;
                }

                ++self->m_windowRev;
                self->m_busPinnedRecord.valid = res.valid;
                self->m_busPinnedRecord.bus = bus;
                self->m_busPinnedRecord.directory = doneJob.directory;
                self->m_busPinnedRecord.recordId = doneJob.recordId;
                self->m_busPinnedRecord.round = doneJob.round;
                self->m_busPinnedRecord.totalPoints = doneJob.totalPoints;
                self->m_busPinnedRecord.triggerMs = doneJob.triggerMs;
                self->m_busPinnedRecord.cacheKey = doneJob.busCacheKey;
                self->m_busPinnedRecord.result = res;
                self->m_busPinnedRecord.generationId = ++self->m_nextResultGenId;

                if (d) {
                    const QString busName = BusProtocolDecoders::busDisplayName(bus);
                    const QString statusTxt = cancelled
                        ? QStringLiteral("全记录 %1 解码已中止（保留 %2 条记录）").arg(busName).arg(res.frameCount())
                        : QStringLiteral("全记录 %1 解码完成：共 %2 条%3")
                              .arg(busName)
                              .arg(res.frameCount())
                              .arg(res.summaryNote.isEmpty() ? QString() : QStringLiteral(" · %1").arg(res.summaryNote));
                    d->setFullDecodeProgress(false, cancelled ? 0 : 100, statusTxt);
                    if (self->m_activeBus == bus)
                        d->setBusOversampleInfo(bus, res.sampleRate);
                }
                if (self->m_activeBus == bus)
                    self->pushGenericBusResultToSide(1, bus, true, res);
            }, Qt::QueuedConnection);
        });
        return;
    }

    if (m_activeBus == ProtocolBusKind::Spi) {
        SpiDecoderConfig cfg = m_spiConfig;
        cfg.enabled = true;
        std::array<SpiDecoder::ChannelScaling, 32> scaling{};
        for (int ch = 0; ch < 32; ++ch) {
            const auto &cd = rpModel->channel(ch);
            const double probe = cd.probe > 0 ? cd.probe : 1.0;
            scaling[ch].scale = rec->info.channelScaleVPerLsb(ch) * probe;
            scaling[ch].offset = rec->info.channelOffsetV(ch) * probe;
            scaling[ch].inverted = cd.inverted;
            scaling[ch].grounded = (cd.coupling == CouplingMode::GND);
        }

        m_activeFullJob = ActiveFullJob{};
        m_activeFullJob.running = true;
        m_activeFullJob.bus = ProtocolBusKind::Spi;
        m_activeFullJob.jobId = jobId;
        m_activeFullJob.directory = rec->info.directory;
        m_activeFullJob.recordId = rec->info.recordId;
        m_activeFullJob.round = rec->round;
        m_activeFullJob.totalPoints = rec->totalPoints;
        m_activeFullJob.triggerMs = trigMs;
        m_activeFullJob.record = rec;
        m_activeFullJob.cancel = cancelFlag;
        m_activeFullJob.spiCfg = cfg;
        m_activeFullJob.spiParamKey = SpiDecodeParamKey::fromConfig(cfg);
        m_activeFullJob.chScaleFingerprints = recordSpiChannelFingerprints(rpModel, rec.get(), cfg);
        m_activeFullJob.streamingGenId = ++m_nextResultGenId;

        if (dock)
            dock->setFullDecodeProgress(true, 0, QStringLiteral("正在准备全记录 SPI 解码..."));

        QtConcurrent::run(ScopeThreadPools::protocolDecodePool(),
                          [self, jobId, rec, cfg, scaling, trigMs, cancelFlag, formatEtaText, forceReparse]() {
            const SpiDecodeResult res = SpiDecoder::decodeSmbRecordingEx(
                *rec, cfg, scaling, trigMs, cancelFlag.get(),
                [self, jobId, formatEtaText](const SerialDecoder::FullDecodeProgressInfo &info) {
                    if (!self) return;
                    const QString rich = formatEtaText(info);
                    QMetaObject::invokeMethod(self, [self, jobId, info, rich]() {
                        if (!self || !self->m_activeFullJob.running || self->m_activeFullJob.jobId != jobId)
                            return;
                        if (auto *d = self->m_host.protocolDockWidget ? self->m_host.protocolDockWidget() : nullptr)
                            d->setFullDecodeProgress(true, info.percent, rich);
                        if (self->m_activeBus == ProtocolBusKind::Spi) {
                            if (auto *pp = self->m_host.replayProtocolPanel ? self->m_host.replayProtocolPanel() : nullptr)
                                pp->refreshStreamingProgress(QStringLiteral("后台解码中 %1%").arg(info.percent));
                            if (auto *area = self->m_host.replayPlotArea ? self->m_host.replayPlotArea() : nullptr) {
                                for (auto *w : area->widgets())
                                    if (w) w->update();
                            }
                        }
                    }, Qt::QueuedConnection);
                },
                [self, jobId, cfg](const std::shared_ptr<const SpiDecodeStore> &store) {
                    if (!self || !store) return;
                    QMetaObject::invokeMethod(self, [self, jobId, cfg, store]() {
                        if (!self || !self->m_activeFullJob.running || self->m_activeFullJob.jobId != jobId)
                            return;
                        SpiDecodeResult liveRes;
                        liveRes.valid = true;
                        liveRes.partial = true;
                        liveRes.sampleRate = store->sampleRate();
                        liveRes.summaryNote = QStringLiteral("后台流式解码中...");
                        liveRes.store = store;
                        if (self->m_activeBus == ProtocolBusKind::Spi) {
                            self->pushSpiResultToSide(
                                1, self->m_spiConfig.enabled ? self->m_spiConfig : cfg,
                                liveRes, self->m_activeFullJob.streamingGenId, true);
                        }
                    }, Qt::QueuedConnection);
                },
                true, forceReparse);

            if (!self) return;
            QMetaObject::invokeMethod(self, [self, jobId, res, cfg, cancelFlag]() {
                if (!self || self->m_activeFullJob.jobId != jobId) return;
                self->m_knownDiskCacheMissKeys.clear();
                const ActiveFullJob doneJob = self->m_activeFullJob;
                self->m_activeFullJob.running = false;
                self->m_activeFullJob.record.reset();

                const bool cancelled = cancelFlag && cancelFlag->load(std::memory_order_relaxed);
                ProtocolDockWidget *d = self->m_host.protocolDockWidget ? self->m_host.protocolDockWidget() : nullptr;

                if (cancelled && !res.hasAnyWords()) {
                    if (d) d->setFullDecodeProgress(false, 0, QStringLiteral("全记录解码已取消"));
                    return;
                }

                ++self->m_windowRev;
                self->m_spiPinnedRecord.valid = res.valid;
                self->m_spiPinnedRecord.directory = doneJob.directory;
                self->m_spiPinnedRecord.recordId = doneJob.recordId;
                self->m_spiPinnedRecord.round = doneJob.round;
                self->m_spiPinnedRecord.totalPoints = doneJob.totalPoints;
                self->m_spiPinnedRecord.triggerMs = doneJob.triggerMs;
                self->m_spiPinnedRecord.paramKey = doneJob.spiParamKey;
                self->m_spiPinnedRecord.chScaleFingerprints = doneJob.chScaleFingerprints;
                self->m_spiPinnedRecord.result = res;
                self->m_spiPinnedRecord.generationId = ++self->m_nextResultGenId;

                if (d) {
                    const QString statusTxt = cancelled
                        ? QStringLiteral("全记录解码已中止（保留 %1 笔事务 / %2 字）")
                              .arg(res.transactionCount()).arg(res.wordCount())
                        : QStringLiteral("全记录解码完成：%1 笔事务 / %2 字%3")
                              .arg(res.transactionCount()).arg(res.wordCount())
                              .arg(res.summaryNote.isEmpty() ? QString() : QStringLiteral(" · %1").arg(res.summaryNote));
                    d->setFullDecodeProgress(false, cancelled ? 0 : 100, statusTxt);
                    if (self->m_activeBus == ProtocolBusKind::Spi)
                        d->setSpiSignalInfo(res.sampleRate, res.measuredSclkHz, res.samplesPerSclk);
                }
                if (self->m_activeBus == ProtocolBusKind::Spi) {
                    self->pushSpiResultToSide(
                        1, self->m_spiConfig.enabled ? self->m_spiConfig : cfg,
                        res, self->m_spiPinnedRecord.generationId, true);
                }
            }, Qt::QueuedConnection);
        });
        return;
    }

    SerialDecoderConfig cfg = m_config;
    cfg.enabled = true;
    std::array<SerialDecoder::ChannelScaling, 32> scaling{};
    for (int ch = 0; ch < 32; ++ch) {
        const auto &cd = rpModel->channel(ch);
        const double probe = cd.probe > 0 ? cd.probe : 1.0;
        scaling[ch].scale = rec->info.channelScaleVPerLsb(ch) * probe;
        scaling[ch].offset = rec->info.channelOffsetV(ch) * probe;
        scaling[ch].inverted = cd.inverted;
        scaling[ch].grounded = (cd.coupling == CouplingMode::GND);
    }

    m_activeFullJob = ActiveFullJob{};
    m_activeFullJob.running = true;
    m_activeFullJob.bus = ProtocolBusKind::Serial;
    m_activeFullJob.jobId = jobId;
    m_activeFullJob.directory = rec->info.directory;
    m_activeFullJob.recordId = rec->info.recordId;
    m_activeFullJob.round = rec->round;
    m_activeFullJob.totalPoints = rec->totalPoints;
    m_activeFullJob.triggerMs = trigMs;
    m_activeFullJob.record = rec;
    m_activeFullJob.cancel = cancelFlag;
    m_activeFullJob.serCfg = cfg;
    m_activeFullJob.serParamKey = DecodeParamKey::fromConfig(cfg);
    m_activeFullJob.chScaleFingerprints = recordChannelFingerprints(rpModel, rec.get(), cfg);
    m_activeFullJob.streamingGenId = ++m_nextResultGenId;

    if (dock)
        dock->setFullDecodeProgress(true, 0, QStringLiteral("正在准备全记录串口解码..."));

    QtConcurrent::run(ScopeThreadPools::protocolDecodePool(),
                      [self, jobId, rec, cfg, scaling, trigMs, cancelFlag, formatEtaText, forceReparse]() {
        const SerialDecodeResult res = SerialDecoder::decodeSmbRecordingEx(
            *rec, cfg, scaling, trigMs, cancelFlag.get(),
            [self, jobId, formatEtaText](const SerialDecoder::FullDecodeProgressInfo &info) {
                if (!self) return;
                const QString rich = formatEtaText(info);
                QMetaObject::invokeMethod(self, [self, jobId, info, rich]() {
                    if (!self || !self->m_activeFullJob.running || self->m_activeFullJob.jobId != jobId)
                        return;
                    if (auto *d = self->m_host.protocolDockWidget ? self->m_host.protocolDockWidget() : nullptr)
                        d->setFullDecodeProgress(true, info.percent, rich);
                    if (self->m_activeBus == ProtocolBusKind::Serial) {
                        if (auto *pp = self->m_host.replayProtocolPanel ? self->m_host.replayProtocolPanel() : nullptr)
                            pp->refreshStreamingProgress(QStringLiteral("后台解码中 %1%").arg(info.percent));
                        if (auto *area = self->m_host.replayPlotArea ? self->m_host.replayPlotArea() : nullptr) {
                            for (auto *w : area->widgets())
                                if (w) w->update();
                        }
                    }
                }, Qt::QueuedConnection);
            },
            [self, jobId, cfg](const std::shared_ptr<const SerialDecodeStore> &store) {
                if (!self || !store) return;
                QMetaObject::invokeMethod(self, [self, jobId, cfg, store]() {
                    if (!self || !self->m_activeFullJob.running || self->m_activeFullJob.jobId != jobId)
                        return;
                    SerialDecodeResult liveRes;
                    liveRes.valid = true;
                    liveRes.partial = true;
                    liveRes.sampleRate = store->sampleRate();
                    liveRes.samplesPerBit = store->samplesPerBit();
                    liveRes.summaryNote = QStringLiteral("后台流式解码中...");
                    liveRes.store = store;
                    if (self->m_activeBus == ProtocolBusKind::Serial) {
                        self->pushResultToSide(
                            1, self->m_config.enabled ? self->m_config : cfg,
                            liveRes, self->m_activeFullJob.streamingGenId, true);
                    }
                }, Qt::QueuedConnection);
            },
            true, forceReparse);

        if (!self) return;
        QMetaObject::invokeMethod(self, [self, jobId, res, cfg, cancelFlag]() {
            if (!self || self->m_activeFullJob.jobId != jobId) return;
            self->m_knownDiskCacheMissKeys.clear();
            const ActiveFullJob doneJob = self->m_activeFullJob;
            self->m_activeFullJob.running = false;
            self->m_activeFullJob.record.reset();

            const bool cancelled = cancelFlag && cancelFlag->load(std::memory_order_relaxed);
            ProtocolDockWidget *d = self->m_host.protocolDockWidget ? self->m_host.protocolDockWidget() : nullptr;

            if (cancelled && !res.hasAnyFrames()) {
                if (d) d->setFullDecodeProgress(false, 0, QStringLiteral("全记录解码已取消"));
                return;
            }

            ++self->m_windowRev;
            self->m_pinnedRecord.valid = res.valid;
            self->m_pinnedRecord.directory = doneJob.directory;
            self->m_pinnedRecord.recordId = doneJob.recordId;
            self->m_pinnedRecord.round = doneJob.round;
            self->m_pinnedRecord.totalPoints = doneJob.totalPoints;
            self->m_pinnedRecord.triggerMs = doneJob.triggerMs;
            self->m_pinnedRecord.paramKey = doneJob.serParamKey;
            self->m_pinnedRecord.chScaleFingerprints = doneJob.chScaleFingerprints;
            self->m_pinnedRecord.result = res;
            self->m_pinnedRecord.generationId = ++self->m_nextResultGenId;

            if (d) {
                const QString statusTxt = cancelled
                    ? QStringLiteral("全记录解码已中止（保留 %1 帧 / %2 包）")
                          .arg(res.frameCount()).arg(res.packetCount())
                    : QStringLiteral("全记录解码完成：%1 帧 / %2 包%3")
                          .arg(res.frameCount()).arg(res.packetCount())
                          .arg(res.summaryNote.isEmpty() ? QString() : QStringLiteral(" · %1").arg(res.summaryNote));
                d->setFullDecodeProgress(false, cancelled ? 0 : 100, statusTxt);
                if (self->m_activeBus == ProtocolBusKind::Serial)
                    d->setSerialOversampleInfo(res.sampleRate, cfg.baudRate);
            }
            if (self->m_activeBus == ProtocolBusKind::Serial) {
                self->pushResultToSide(
                    1, self->m_config.enabled ? self->m_config : cfg,
                    res, self->m_pinnedRecord.generationId, true);
            }
        }, Qt::QueuedConnection);
    });
}

void ProtocolDecodeController::cancelFullRecordDecode()
{
    if (m_activeFullJob.cancel)
        m_activeFullJob.cancel->store(true, std::memory_order_relaxed);
    if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr) {
        if (m_activeFullJob.running)
            dock->setFullDecodeProgress(false, 0, QStringLiteral("正在中止全记录解码..."));
    }
}

void ProtocolDecodeController::onReplayRecordChanged(const QString &directory, quint64 recordId, quint32 round)
{
    if (!m_activeFullJob.running) return;
    if (m_activeFullJob.directory == directory &&
        m_activeFullJob.recordId == recordId &&
        m_activeFullJob.round == round) {
        return;
    }
    ++m_fullJobId;
    if (m_activeFullJob.cancel)
        m_activeFullJob.cancel->store(true, std::memory_order_relaxed);
    m_activeFullJob.running = false;
    m_activeFullJob.record.reset();
    if (auto *dock = m_host.protocolDockWidget ? m_host.protocolDockWidget() : nullptr)
        dock->setFullDecodeProgress(false, 0, QStringLiteral("已切换回放记录，原全记录解码已自动中止"));
}
