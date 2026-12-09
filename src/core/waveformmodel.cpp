#include "waveformmodel.h"
#include "scope_simd.h"
#include "scope_thread_pools.h"
#include "voltageconverter.h"
#include <QFuture>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>
#include <limits>

constexpr int WaveformModel::kMathChannelIndex;
constexpr int WaveformModel::kRefCount;

namespace {
constexpr size_t kMaxAvgMemoryBytes = 48u * 1024u * 1024u;
}

WaveformModel::WaveformModel(QObject *parent, int numChannels, bool allocateRings)
    : QObject(parent)
    , m_ringsAllowed(allocateRings)
{
    if (numChannels > static_cast<int>(WD6522_CHANNEL_COUNT)) numChannels = WD6522_CHANNEL_COUNT;
    if (numChannels < 1) numChannels = 1;

    // 延迟按需分配各通道环形缓冲（避免 4 路 WD7104 启动即无条件占用 32 路 = 64 MB 内存）
    m_channels.reserve(numChannels);
    for (int i = 0; i < numChannels; ++i) {
        auto ch = std::make_unique<ChannelData>(false);
        ch->color = defaultColor(i);
        m_channels.push_back(std::move(ch));
    }
    m_refs[0].color = QColor(0xE8, 0xEC, 0xF5);
    m_refs[1].color = QColor(0xC0, 0xA8, 0xFF);
}

SpscRingI16 *WaveformModel::ensureChannelRing(int ch, size_t capacity)
{
    if (!m_ringsAllowed || ch < 0 || ch >= numChannels()) return nullptr;
    auto &cd = *m_channels[ch];
    if (!cd.ring || (capacity > 0 && cd.ring->capacity() != capacity)) {
        const size_t cap = capacity > 0 ? capacity : (1u << 20);
        cd.ring = std::make_unique<SpscRingI16>(cap);
    }
    return cd.ring.get();
}

QColor WaveformModel::defaultColor(int ch)
{
    static const QColor kColors[] = { QColor(0xFF, 0xE4, 0x00),
                                      QColor(0x00, 0xE5, 0xFF),
                                      QColor(0xFF, 0x3D, 0xFF),
                                      QColor(0x4C, 0xFF, 0x66) };
    return kColors[ch % 4];
}

void WaveformModel::setChannelColor(int ch, const QColor &c)
{
    if (ch < 0 || ch >= (int)m_channels.size() || m_channels[ch]->color == c) return;
    m_channels[ch]->color = c;
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelEnabled(int ch, bool en)
{
    if (ch < 0 || ch >= (int)m_channels.size()) return;
    if (m_channels[ch]->enabled == en) return;
    m_channels[ch]->enabled = en;
    if (en && m_ringsAllowed && !m_channels[ch]->ring)
        ensureChannelRing(ch);
    if (!en) clearChannelAccum(*m_channels[ch]);
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelVisible(int ch, bool vis)
{
    if (ch < 0 || ch >= (int)m_channels.size()) return;
    m_channels[ch]->visible = vis;
    emit dataChanged();
}

void WaveformModel::setChannelAlias(int ch, const QString &alias)
{
    if (ch < 0 || ch >= numChannels()) return;
    if (m_channels[ch]->alias == alias) return;
    m_channels[ch]->alias = alias;
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelCoupling(int ch, CouplingMode c)
{
    if (ch < 0 || ch >= numChannels() || m_channels[ch]->coupling == c) return;
    m_channels[ch]->coupling = c;
    clearChannelAccum(*m_channels[ch]);
    reprocessChannelCapture(ch, false);
    ++m_dataVersion;
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelProbe(int ch, double probe, const QString &unit)
{
    if (ch < 0 || ch >= numChannels()) return;
    const double p = qBound(0.0001, probe, 100000.0);
    const QString u = unit.isEmpty() ? QStringLiteral("V") : unit;
    if (qFuzzyCompare(m_channels[ch]->probe, p) && m_channels[ch]->unit == u) return;
    m_channels[ch]->probe = p;
    m_channels[ch]->unit = u;
    clearChannelAccum(*m_channels[ch]);
    reprocessChannelCapture(ch, false);
    ++m_dataVersion;
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelInverted(int ch, bool inverted)
{
    if (ch < 0 || ch >= numChannels() || m_channels[ch]->inverted == inverted) return;
    m_channels[ch]->inverted = inverted;
    clearChannelAccum(*m_channels[ch]);
    reprocessChannelCapture(ch, false);
    ++m_dataVersion;
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelBwLimitHz(int ch, int bwHz)
{
    if (ch < 0 || ch >= numChannels() || m_channels[ch]->bwLimitHz == bwHz) return;
    m_channels[ch]->bwLimitHz = qMax(0, bwHz);
    clearChannelAccum(*m_channels[ch]);
    reprocessChannelCapture(ch, false);
    ++m_dataVersion;
    emit channelConfigChanged(ch);
    emit dataChanged();
}

void WaveformModel::setChannelDisplayScale(int ch, double vPerDiv)
{
    if (ch < 0 || ch >= numChannels()) return;
    const double clamped = qBound(0.0001, vPerDiv, 1000000.0);
    if (qFuzzyCompare(m_channels[ch]->displayVoltPerDiv, clamped)) return;
    m_channels[ch]->displayVoltPerDiv = clamped;
    emit channelDisplayChanged(ch);
}

void WaveformModel::setChannelDisplayOffset(int ch, double offsetVal)
{
    if (ch < 0 || ch >= numChannels()) return;
    const double clamped = qBound(-1.0e6, offsetVal, 1.0e6);
    if (qFuzzyCompare(m_channels[ch]->displayOffsetV + 1.0, clamped + 1.0)) return;
    m_channels[ch]->displayOffsetV = clamped;
    emit channelDisplayChanged(ch);
}

void WaveformModel::notifyChannelAppearanceChanged(int ch)
{
    emit channelConfigChanged(ch);
    emit dataChanged();
}

QList<int> WaveformModel::visibleChannels() const
{
    QList<int> list;
    for (int i = 0; i < (int)m_channels.size(); ++i)
        if (m_channels[i]->visible) list.append(i);
    return list;
}

QList<int> WaveformModel::enabledChannels() const
{
    QList<int> list;
    for (int i = 0; i < (int)m_channels.size(); ++i)
        if (m_channels[i]->enabled) list.append(i);
    return list;
}

quint32 WaveformModel::enabledChannelMask() const
{
    quint32 mask = 0;
    const int n = qMin(static_cast<int>(m_channels.size()), 32);
    for (int i = 0; i < n; ++i)
        if (m_channels[i]->enabled) mask |= (1u << i);
    return mask;
}

int WaveformModel::samplesPerScreen(int ch) const
{
    const int idx = qBound(0, ch, (int)m_channels.size() - 1);
    const ChannelData &c = *m_channels[idx];
    if (c.sampleRate <= 0.0 || m_timeScaleMs <= 0.0) return 730;
    const double sps = c.sampleRate * (m_timeScaleMs / 1000.0) * 10.0;
    if (sps < 64.0)  return 64;
    if (sps > 4000000.0) return 4000000;
    return (int)sps;
}

void WaveformModel::notifyDataArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints)
{
    Q_UNUSED(chMask);
    Q_UNUSED(firstPoint);
    m_totalPushed = totalPoints;
    ++m_dataVersion;
    emit dataChanged();
}

void WaveformModel::publishState(TrigState st)
{
    m_trigState = st;
    switch (st) {
    case TrigState::Idle:       m_extState = QStringLiteral("空闲");   break;
    case TrigState::Wait:       m_extState = QStringLiteral("WAIT");   break;
    case TrigState::Triggered:  m_extState = QStringLiteral("TRIG");   break;
    case TrigState::Stopped:    m_extState = QStringLiteral("STOP");   break;
    case TrigState::Replay:     m_extState = QStringLiteral("REPLAY"); break;
    }
    emit trigStateChanged(m_extState);
}

QString WaveformModel::trigStateText() const { return m_extState; }

void WaveformModel::setTrigLevel(double v)
{
    if (qFuzzyCompare(v, m_trigLevel)) return;
    m_trigLevel = v;
    emit trigLevelChanged(v);
}

void WaveformModel::setTrigHorizontalPos(double posDiv)
{
    const double clamped = qBound(-5.0, posDiv, 5.0);
    if (qFuzzyCompare(clamped, m_trigHorizontalPos)) return;
    m_trigHorizontalPos = clamped;
    emit trigHorizontalPosChanged(m_trigHorizontalPos);
}

void WaveformModel::setTrigMode(TrigMode m)
{
    if (m == m_trigMode) return;
    m_trigMode = m;
    publishState(m_running ? TrigState::Wait : TrigState::Stopped);
    emit trigModeChanged(m);
}

void WaveformModel::setPulseWidthRangeUs(double minUs, double maxUs)
{
    m_pulseMinUs = qBound(0.1, minUs, 6553.5);
    m_pulseMaxUs = qBound(m_pulseMinUs, maxUs, 6553.5);
}

void WaveformModel::setTrigHoldoffMs(double ms)
{
    m_trigHoldoffMs = qBound(0.0, ms, 10000.0);
}

void WaveformModel::setRunning(bool running)
{
    if (running == m_running) return;
    m_running = running;
    if (running) {
        m_armed       = true;
        m_havePrevSrc = false;
        m_nextAutoAt  = m_totalPushed;
        publishState(TrigState::Wait);
    } else {
        publishState(TrigState::Stopped);
    }
}

void WaveformModel::rearmTrigger()
{
    m_armed       = true;
    m_havePrevSrc = false;
    m_nextAutoAt  = m_totalPushed;
    publishState(TrigState::Wait);
}

void WaveformModel::clearChannelAccum(ChannelData &ch)
{
    ch.avgHistory.clear();
    QVector<double>().swap(ch.avgSum);
    ch.envelopeMin.clear();
    ch.envelopeMax.clear();
    ch.avgEpoch = 0;
    ch.envEpoch = 0;
}

void WaveformModel::clearAllBuffers()
{
    clearCapturePreview();
    m_completedCapture = {};
    m_captureEndMs = 0.0;
    for (auto &ch : m_channels) {
        QVector<qint16>().swap(ch->samples);
        QVector<double>().swap(ch->processedSamples);
        clearChannelAccum(*ch);
        if (ch->ring) ch->ring->clear();
        ch->offlineData = false;
        ch->hwAcCoupled = false;
        ch->displayedSequence = ch->ring ? ch->ring->totalWritten() : 0;
        ch->triggerOffset = -1;
    }
    m_totalPushed = 0;
    m_nextAutoAt  = 0;
    m_havePrevSrc = false;
    m_armed       = true;
    ++m_dataVersion;
    emit buffersCleared();
    emit dataChanged();
}

void WaveformModel::setAcqProcessMode(AcqProcessMode mode)
{
    if (m_acqProcessMode == mode) return;
    m_acqProcessMode = mode;
    resetAccumulation();
    rebuildCaptureProcessed(true);
    emit processingChanged();
    emit dataChanged();
}

void WaveformModel::setAverageCount(int count)
{
    const int c = qBound(2, count, 64);
    if (m_averageCount == c) return;
    m_averageCount = c;
    for (auto &ch : m_channels) {
        bool trimmed = false;
        while (static_cast<int>(ch->avgHistory.size()) > c) {
            if (!ch->avgSum.isEmpty() && ch->avgSum.size() == ch->avgHistory.front().size()) {
                double * __restrict sPtr = ch->avgSum.data();
                const float * __restrict oldPtr = ch->avgHistory.front().constData();
                const int n = ch->avgSum.size();
                for (int i = 0; i < n; ++i) sPtr[i] -= double(oldPtr[i]);
            } else {
                trimmed = true;
            }
            ch->avgHistory.pop_front();
        }
        if (trimmed) ch->avgSum.clear();
    }
    rebuildCaptureProcessed(false);
    emit processingChanged();
    emit dataChanged();
}

void WaveformModel::resetAccumulation(int ch)
{
    if (ch >= 0 && ch < numChannels()) {
        clearChannelAccum(*m_channels[ch]);
    } else {
        for (auto &c : m_channels) clearChannelAccum(*c);
    }
    emit processingChanged();
}

void WaveformModel::reprocessChannelCapture(int ch, bool newFrame)
{
    if (ch < 0 || ch >= numChannels()) return;
    auto &cd = *m_channels[ch];
    const auto &completed = m_completedCapture;
    if (!completed.received || !(completed.mask & (1u << ch)) || cd.samples.isEmpty()) {
        QVector<double>().swap(cd.processedSamples);
        return;
    }

    // 默认 Sample / PeakDetect 模式不再常驻 64M 全长 QVector<double>（节省 2–6 GB 内存 + 消除 UI 线程阻塞），
    // 绘图/光标/测量直接按需从紧凑 qint16 原始缓冲 + 极值金字塔 + 视窗局部调理转换。
    if (m_acqProcessMode == AcqProcessMode::Sample || m_acqProcessMode == AcqProcessMode::PeakDetect) {
        QVector<double>().swap(cd.processedSamples);
        return;
    }

    const int n = qMin(completed.points, cd.samples.size());
    ChannelConditionParams params = cd.conditionParams(
        (completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
    params.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
    params.cardRange = completed.cardRange;

    // Average 模式零中间缓冲直通 AVX2 融合快路径（无带宽限制且无对齐偏移时省去每帧数 MB double 临时分配）
    if (m_acqProcessMode == AcqProcessMode::Average && newFrame && n > 0 &&
        params.coupling != CouplingMode::GND &&
        !(params.bwLimitHz > 0 && params.sampleRate > 0.0 && double(params.bwLimitHz) < params.sampleRate * 0.48)) {
        const int shift = (completed.triggerPointExact > 0.0)
            ? qRound(completed.triggerPointExact - double(completed.triggerPoint))
            : 0;
        if (shift == 0) {
            const int activeChCount = qMax(1, static_cast<int>(qPopulationCount(completed.mask)));
            const size_t maxPerChBytes = kMaxAvgMemoryBytes / size_t(activeChCount);
            const int maxHistory = qMax(1, static_cast<int>(maxPerChBytes / (size_t(n) * sizeof(float))));
            const int targetHistory = qBound(1, m_averageCount, maxHistory);
            if (!cd.avgHistory.empty() && cd.avgHistory.back().size() != n) {
                cd.avgHistory.clear();
                cd.avgSum.clear();
            }
            const double scale = ScopeDsp::effectiveScale(params);
            const bool softAc = (params.coupling == CouplingMode::AC && !params.hardwareAcApplied);
            double offset = params.offsetV;
            if (softAc) {
                double meanCode = 0.0;
                if (completed.hasMeanCode[ch]) {
                    meanCode = completed.meanCode[ch];
                } else {
                    qint16 mn = 0, mx = 0;
                    qint64 s = 0;
                    ScopeSimd::minMaxSumI16(cd.samples.constData(), n, mn, mx, s);
                    meanCode = double(s) / double(n);
                }
                offset = -meanCode * scale;
            }
            const qint16 *rawPtr = cd.samples.constData();
            if (!cd.processedSamples.isDetached()) cd.processedSamples = QVector<double>(n);
            else cd.processedSamples.resize(n);

            const bool evicting = static_cast<int>(cd.avgHistory.size()) >= targetHistory && !cd.avgHistory.empty();
            if (evicting && cd.avgHistory.front().size() == n && cd.avgSum.size() == n &&
                static_cast<int>(cd.avgHistory.size()) == targetHistory) {
                QVector<float> frame = std::move(cd.avgHistory.front());
                cd.avgHistory.pop_front();
                cd.avgEpoch = targetHistory;
                ScopeSimd::avgAccumDirectI16(rawPtr, frame.data(), cd.avgSum.data(),
                                             cd.processedSamples.data(), n, scale, offset,
                                             1.0 / double(cd.avgEpoch), 2);
                cd.avgHistory.push_back(std::move(frame));
                return;
            }
            if (!evicting && (cd.avgHistory.empty() || cd.avgSum.size() == n)) {
                QVector<float> frame(n);
                const bool isFirst = cd.avgHistory.empty();
                if (isFirst) cd.avgSum.resize(n);
                cd.avgEpoch = static_cast<int>(cd.avgHistory.size()) + 1;
                ScopeSimd::avgAccumDirectI16(rawPtr, frame.data(), cd.avgSum.data(),
                                             cd.processedSamples.data(), n, scale, offset,
                                             1.0 / double(cd.avgEpoch), isFirst ? 0 : 1);
                cd.avgHistory.push_back(std::move(frame));
                return;
            }
        }
    }

    QVector<double> current;
    ScopeDsp::conditionSamplesInPlace(cd.samples.constData(), n, params, current);

    if (m_acqProcessMode == AcqProcessMode::HiRes) {
        const int boxW = qBound(4, n / 400, 16);
        cd.processedSamples = ScopeDsp::applyHiRes(current, boxW);
        return;
    }

    if (m_acqProcessMode == AcqProcessMode::Average) {
        // Align sub-sample or sample jitter if triggered cleanly
        const int shift = (completed.triggerPointExact > 0.0)
            ? qRound(completed.triggerPointExact - double(completed.triggerPoint))
            : 0;
        const int activeChCount = qMax(1, static_cast<int>(qPopulationCount(completed.mask)));
        const size_t maxPerChBytes = kMaxAvgMemoryBytes / size_t(activeChCount);
        const int maxHistory = (n > 0) ? qMax(1, static_cast<int>(maxPerChBytes / (size_t(n) * sizeof(float)))) : 1;
        const int targetHistory = qBound(1, m_averageCount, maxHistory);
        if (!cd.avgHistory.empty() && cd.avgHistory.back().size() != n) {
            cd.avgHistory.clear();
            cd.avgSum.clear();
        }
        if (newFrame || cd.avgHistory.empty()) {
            // Reuse evicted frame buffer when ring is full to eliminate heap alloc/free per frame!
            QVector<float> frame;
            const bool evicting = static_cast<int>(cd.avgHistory.size()) >= targetHistory && !cd.avgHistory.empty();
            if (evicting && cd.avgHistory.front().size() == n && cd.avgSum.size() == n) {
                frame = std::move(cd.avgHistory.front());
                cd.avgHistory.pop_front();
                // Single fused O(N) pass: subtract old frame, store new frame, add new frame!
                float * __restrict fPtr = frame.data();
                double * __restrict sPtr = cd.avgSum.data();
                const double * __restrict cPtr = current.constData();
                if (shift == 0) {
                    for (int i = 0; i < n; ++i) {
                        const float nv = static_cast<float>(cPtr[i]);
                        sPtr[i] += double(nv) - double(fPtr[i]);
                        fPtr[i] = nv;
                    }
                } else {
                    for (int i = 0; i < n; ++i) {
                        const int srcIdx = qBound(0, i + shift, n - 1);
                        const float nv = static_cast<float>(cPtr[srcIdx]);
                        sPtr[i] += double(nv) - double(fPtr[i]);
                        fPtr[i] = nv;
                    }
                }
                cd.avgHistory.push_back(std::move(frame));
                while (static_cast<int>(cd.avgHistory.size()) > targetHistory) {
                    const float * __restrict oldP = cd.avgHistory.front().constData();
                    for (int i = 0; i < n; ++i) sPtr[i] -= double(oldP[i]);
                    cd.avgHistory.pop_front();
                }
            } else {
                frame.resize(n);
                float * __restrict fPtr = frame.data();
                const double * __restrict cPtr = current.constData();
                if (shift == 0) {
                    for (int i = 0; i < n; ++i) fPtr[i] = static_cast<float>(cPtr[i]);
                } else {
                    for (int i = 0; i < n; ++i) fPtr[i] = static_cast<float>(cPtr[qBound(0, i + shift, n - 1)]);
                }
                if (cd.avgHistory.empty() || cd.avgSum.size() != n) {
                    cd.avgSum.resize(n);
                    double * __restrict sPtr = cd.avgSum.data();
                    if (cd.avgHistory.empty()) {
                        for (int i = 0; i < n; ++i) sPtr[i] = double(fPtr[i]);
                    } else {
                        std::fill(sPtr, sPtr + n, 0.0);
                        for (const auto &hf : cd.avgHistory) {
                            const float * __restrict hp = hf.constData();
                            for (int i = 0; i < n; ++i) sPtr[i] += double(hp[i]);
                        }
                        for (int i = 0; i < n; ++i) sPtr[i] += double(fPtr[i]);
                    }
                } else {
                    double * __restrict sPtr = cd.avgSum.data();
                    for (int i = 0; i < n; ++i) sPtr[i] += double(fPtr[i]);
                }
                cd.avgHistory.push_back(std::move(frame));
                while (static_cast<int>(cd.avgHistory.size()) > targetHistory) {
                    double * __restrict sPtr = cd.avgSum.data();
                    const float * __restrict oldP = cd.avgHistory.front().constData();
                    for (int i = 0; i < n; ++i) sPtr[i] -= double(oldP[i]);
                    cd.avgHistory.pop_front();
                }
            }
        } else if (cd.avgSum.size() != n && !cd.avgHistory.empty()) {
            cd.avgSum.resize(n);
            double * __restrict sPtr = cd.avgSum.data();
            std::fill(sPtr, sPtr + n, 0.0);
            for (const auto &hf : cd.avgHistory) {
                const float * __restrict hp = hf.constData();
                for (int i = 0; i < n; ++i) sPtr[i] += double(hp[i]);
            }
        }
        cd.avgEpoch = static_cast<int>(cd.avgHistory.size());
        if (cd.avgEpoch == 0) {
            cd.processedSamples = std::move(current);
        } else {
            if (!cd.processedSamples.isDetached()) cd.processedSamples = QVector<double>(n);
            else cd.processedSamples.resize(n);
            const double invCount = 1.0 / double(cd.avgEpoch);
            const double * __restrict sPtr = cd.avgSum.constData();
            double * __restrict outPtr = cd.processedSamples.data();
            for (int i = 0; i < n; ++i) outPtr[i] = sPtr[i] * invCount;
        }
        return;
    }

    if (m_acqProcessMode == AcqProcessMode::Envelope) {
        if (cd.envelopeMin.size() != n || cd.envelopeMax.size() != n) {
            cd.envelopeMin = current;
            cd.envelopeMax = current;
            cd.envEpoch = 1;
        } else if (newFrame) {
            const double * __restrict cPtr = current.constData();
            double * __restrict mnPtr = cd.envelopeMin.data();
            double * __restrict mxPtr = cd.envelopeMax.data();
            for (int i = 0; i < n; ++i) {
                const double v = cPtr[i];
                if (v < mnPtr[i]) mnPtr[i] = v;
                if (v > mxPtr[i]) mxPtr[i] = v;
            }
            ++cd.envEpoch;
        }
        cd.processedSamples = std::move(current);
        return;
    }

    cd.processedSamples = std::move(current);
}

void WaveformModel::rebuildCaptureProcessed(bool newFrame)
{
    QVector<int> activeChs;
    for (int ch = 0; ch < numChannels(); ++ch) {
        if (m_completedCapture.received && (m_completedCapture.mask & (1u << ch)))
            activeChs.append(ch);
        else
            m_channels[ch]->processedSamples.clear();
    }
    const bool useParallel = activeChs.size() >= 2 &&
        m_acqProcessMode != AcqProcessMode::Sample &&
        m_acqProcessMode != AcqProcessMode::PeakDetect &&
        m_completedCapture.points >= 65536;
    if (useParallel) {
        QVector<QFuture<void>> futs;
        futs.reserve(activeChs.size());
        for (int ch : activeChs) {
            futs.append(QtConcurrent::run(ScopeThreadPools::computePool(),
                [this, ch, newFrame]() { reprocessChannelCapture(ch, newFrame); }));
        }
        for (auto &f : futs) f.waitForFinished();
    } else {
        for (int ch : activeChs)
            reprocessChannelCapture(ch, newFrame);
    }
    ++m_dataVersion;
}

bool WaveformModel::getProcessedSeries(int ch, QVector<double> &out, bool *outHasEnvelope) const
{
    if (outHasEnvelope) *outHasEnvelope = false;
    if (ch < 0 || ch >= numChannels()) return false;
    const auto &cd = *m_channels[ch];
    if (!m_completedCapture.received || !(m_completedCapture.mask & (1u << ch)) || cd.processedSamples.isEmpty())
        return false;
    out = cd.processedSamples;
    if (outHasEnvelope && m_acqProcessMode == AcqProcessMode::Envelope &&
        cd.envelopeMin.size() == out.size() && cd.envelopeMax.size() == out.size())
        *outHasEnvelope = true;
    return true;
}

QVector<double> WaveformModel::recentPhysicalSamples(int ch, int maxPoints, double *outRate,
                                                    bool contiguousOnly) const
{
    if (outRate) *outRate = 0.0;
    if (ch < 0 || ch >= numChannels()) return {};
    const auto &cd = *m_channels[ch];
    const auto &completed = m_completedCapture;
    if (completed.received && (completed.mask & (1u << ch))) {
        if (!cd.processedSamples.isEmpty()) {
            if (outRate) *outRate = completed.sampleRate;
            const int n = cd.processedSamples.size();
            if (maxPoints > 0 && n > maxPoints)
                return cd.processedSamples.mid(n - maxPoints);
            return cd.processedSamples;
        }
        if (!cd.samples.isEmpty()) {
            if (outRate) *outRate = completed.sampleRate;
            const int avail = qMin(completed.points, cd.samples.size());
            if (avail <= 0) return {};
            const int take = (maxPoints > 0 && avail > maxPoints) ? maxPoints : avail;
            ChannelConditionParams params = cd.conditionParams(
                (completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
            params.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
            params.cardRange = completed.cardRange;
            QVector<double> out = ScopeDsp::conditionSamples(
                cd.samples.constData() + (avail - take), take, params);
            if (m_acqProcessMode == AcqProcessMode::HiRes) {
                const int boxW = qBound(4, out.size() / 400, 16);
                out = ScopeDsp::applyHiRes(out, boxW);
            }
            return out;
        }
    }
    if (outRate) *outRate = cd.sampleRate;
    QVector<qint16> raw;
    if (!cd.offlineData && cd.ring && cd.ring->available() > 0) {
        quint32 count = qMin(cd.ring->available(), quint32(qBound(64, maxPoints, 1048576)));
        if (contiguousOnly && cd.ring->indexed()) {
            const quint64 end = cd.ring->endPoint();
            const auto spans = cd.ring->pointSpans(end > count ? end - count : 0, end);
            if (!spans.isEmpty()) count = quint32(spans.last().end - spans.last().first);
        }
        raw.resize(static_cast<int>(count));
        raw.resize(static_cast<int>(cd.ring->readWindowBack(raw.data(), count)));
    } else if (!cd.samples.isEmpty()) {
        const int take = maxPoints > 0 ? qMin(cd.samples.size(), maxPoints) : cd.samples.size();
        raw = cd.samples.mid(cd.samples.size() - take);
    }
    if (raw.isEmpty()) return {};
    QVector<double> out = ScopeDsp::conditionSamples(
        raw.constData(), raw.size(), cd.conditionParams(cd.hwAcCoupled));
    if (m_acqProcessMode == AcqProcessMode::HiRes) {
        const int boxW = qBound(4, out.size() / 400, 16);
        out = ScopeDsp::applyHiRes(out, boxW);
    }
    return out;
}

void WaveformModel::setMathConfig(const MathConfig &cfg)
{
    m_mathConfig = cfg;
    emit processingChanged();
    emit dataChanged();
}

QVector<double> WaveformModel::computeMathSeries(double *outRate, QString *outUnit) const
{
    if (!m_mathConfig.enabled) return {};
    double rateA = 0.0, rateB = 0.0;
    const QVector<double> a = recentPhysicalSamples(m_mathConfig.srcA, 262144, &rateA);
    QVector<double> b;
    const bool singleSrc = (m_mathConfig.op == MathOp::Diff ||
                            m_mathConfig.op == MathOp::Integ ||
                            m_mathConfig.op == MathOp::LowPass);
    if (!singleSrc)
        b = recentPhysicalSamples(m_mathConfig.srcB, 262144, &rateB);
    if (outRate) *outRate = rateA > 0.0 ? rateA : rateB;
    const QString unitA = (m_mathConfig.srcA >= 0 && m_mathConfig.srcA < numChannels())
        ? m_channels[m_mathConfig.srcA]->unit : QStringLiteral("V");
    const QString unitB = (m_mathConfig.srcB >= 0 && m_mathConfig.srcB < numChannels())
        ? m_channels[m_mathConfig.srcB]->unit : QStringLiteral("V");
    return ScopeDsp::computeMath(m_mathConfig, a, b, rateA > 0.0 ? rateA : rateB, unitA, unitB, outUnit);
}

void WaveformModel::setFftConfig(const FftConfig &cfg)
{
    m_fftConfig = cfg;
}

bool WaveformModel::captureRefWaveform(int slot, int sourceCh)
{
    if (slot < 0 || slot >= kRefCount || sourceCh < 0 || sourceCh >= numChannels()) return false;
    double rate = 0.0;
    const QVector<double> vals = recentPhysicalSamples(sourceCh, 262144, &rate);
    if (vals.isEmpty()) return false;
    const auto &cd = *m_channels[sourceCh];
    RefWaveform &ref = m_refs[slot];
    ref.valid = true;
    ref.visible = true;
    ref.label = QStringLiteral("R%1 (%2)").arg(slot + 1).arg(cd.displayName(sourceCh));
    ref.unit = cd.unit;
    ref.sampleRate = rate > 0.0 ? rate : cd.sampleRate;
    ref.triggerPointExact = m_completedCapture.received ? m_completedCapture.triggerPointExact : 0.0;
    ref.scalePerDiv = cd.displayVoltPerDiv;
    ref.offsetVal = cd.displayOffsetV;
    ref.values = vals;
    emit processingChanged();
    emit dataChanged();
    return true;
}

void WaveformModel::setRefVisible(int slot, bool visible)
{
    if (slot < 0 || slot >= kRefCount || !m_refs[slot].valid) return;
    if (m_refs[slot].visible == visible) return;
    m_refs[slot].visible = visible;
    emit processingChanged();
    emit dataChanged();
}

void WaveformModel::clearRefWaveform(int slot)
{
    if (slot < 0 || slot >= kRefCount) return;
    m_refs[slot].valid = false;
    m_refs[slot].visible = false;
    m_refs[slot].values.clear();
    emit processingChanged();
    emit dataChanged();
}

const RefWaveform &WaveformModel::refWaveform(int slot) const
{
    static const RefWaveform empty{};
    if (slot < 0 || slot >= kRefCount) return empty;
    return m_refs[slot];
}

void WaveformModel::showCaptureProgress(quint32 mask, int received, int points, quint32 rate,
                                        const ch_cfg_t &channels, uint8_t cardRange,
                                        const WaveFileTrigger &trigger, quint32 hwAcMask)
{
    auto &preview = m_capturePreview;
    if (received <= preview.received) return;
    for (int ch = 0; ch < numChannels(); ++ch) {
        if (mask & (1u << ch)) {
            const auto *ring = channel(ch).ring.get();
            if (!ring || ring->available() < quint32(received))
                return;
        }
    }
    preview.mask = mask;
    preview.hwAcMask = hwAcMask;
    preview.points = points;
    preview.sampleRate = rate;
    preview.triggerPoint = trigger.point;
    preview.triggerPointExact = double(trigger.point);
    preview.trigger = trigger;
    preview.cardRange = cardRange;
    preview.channels = channels;
    std::vector<qint16> samples(8192);
    for (int ch = 0; ch < numChannels(); ++ch) {
        if (!(mask & (1u << ch))) continue;
        const auto *ringPtr = channel(ch).ring.get();
        if (!ringPtr) continue;
        const auto &ring = *ringPtr;
        auto &peaks = preview.peaks[ch];
        const int targetBlocks = (received + CapturePreview::blockPoints - 1) / CapturePreview::blockPoints;
        if (peaks.capacity() < targetBlocks) peaks.reserve(targetBlocks);
        const quint32 available = ring.available();
        for (int first = preview.received; first < received;) {
            const int count = qMin(received - first, int(samples.size()));
            ring.readWindowBack(samples.data(), quint32(count), available - quint32(first + count));
            const qint16 *sPtr = samples.data();
            for (int i = 0; i < count; ++i) {
                const int index = first + i;
                const qint16 value = sPtr[i];
                if ((index & (CapturePreview::blockPoints - 1)) == 0) {
                    peaks.append({index, index, value, value});
                } else {
                    auto &peak = peaks.last();
                    if (value < peak.minimum) { peak.minimum = value; peak.minimumPoint = index; }
                    if (value > peak.maximum) { peak.maximum = value; peak.maximumPoint = index; }
                }
            }
            first += count;
        }
    }
    preview.received = received;
    emit capturePreviewChanged();
}

void WaveformModel::commitCompletedCapture(quint32 mask, int points, quint32 rate,
                                           const ch_cfg_t &channels, uint8_t cardRange,
                                           const WaveFileTrigger &trigger, quint8 triggerEvent,
                                           double exactTriggerPoint, quint32 hwAcMask)
{
    CapturePreview completed;
    completed.mask = mask;
    completed.hwAcMask = hwAcMask;
    completed.points = points;
    completed.received = points;
    completed.sampleRate = rate;
    completed.triggerPoint = trigger.point;
    completed.triggerPointExact = exactTriggerPoint;
    completed.triggerEvent = triggerEvent;
    completed.trigger = trigger;
    completed.trigger.event = triggerEvent;
    completed.cardRange = cardRange;
    completed.channels = channels;

    QVector<int> activeChs;
    for (int ch = 0; ch < numChannels(); ++ch) {
        if (mask & (1u << ch)) activeChs.append(ch);
    }

    auto buildChannelPeaks = [&](int ch) {
        const auto &samples = channel(ch).samples;
        const int available = qMin(points, samples.size());
        auto &peaks = completed.peaks[ch];
        const int numBlocks = (available + CapturePreview::blockPoints - 1) / CapturePreview::blockPoints;
        peaks.resize(numBlocks);
        CapturePreviewPeak *pkOut = peaks.data();
        const qint16 *sPtr = samples.constData();
        qint64 sumCode = 0;
        const bool useAvx2 = ScopeSimd::hasAvx2();
        for (int blkIdx = 0; blkIdx < numBlocks; ++blkIdx) {
            const int i = blkIdx * CapturePreview::blockPoints;
            const int blkLen = qMin(CapturePreview::blockPoints, available - i);
            qint16 mn = 0, mx = 0;
            int minPt = i, maxPt = i;
#if SCOPE_SIMD_X86_GCC
            if (useAvx2) {
                ScopeSimd::blockPeak64_avx2(sPtr + i, i, blkLen, mn, minPt, mx, maxPt, sumCode);
                pkOut[blkIdx] = {minPt, maxPt, mn, mx};
                continue;
            }
#endif
            mn = mx = sPtr[i];
            sumCode += mn;
            for (int k = 1; k < blkLen; ++k) {
                const qint16 v = sPtr[i + k];
                sumCode += v;
                if (v < mn) { mn = v; minPt = i + k; }
                if (v > mx) { mx = v; maxPt = i + k; }
            }
            pkOut[blkIdx] = {minPt, maxPt, mn, mx};
        }
        CapturePreview::buildL2Peaks(peaks, completed.peaksL2[ch]);
        completed.meanCode[ch] = available > 0 ? (double(sumCode) / double(available)) : 0.0;
        completed.hasMeanCode[ch] = (available > 0);
    };

    if (activeChs.size() >= 2 && points >= 131072) {
        QVector<QFuture<void>> futs;
        futs.reserve(activeChs.size());
        for (int ch : activeChs) {
            futs.append(QtConcurrent::run(ScopeThreadPools::computePool(),
                [&buildChannelPeaks, ch]() { buildChannelPeaks(ch); }));
        }
        for (auto &f : futs) f.waitForFinished();
    } else {
        for (int ch : activeChs) buildChannelPeaks(ch);
    }

    m_completedCapture = std::move(completed);
    m_capturePreview = {};
    rebuildCaptureProcessed(true);
}

void WaveformModel::completeCapturePreview(quint8 triggerEvent)
{
    m_capturePreview.triggerEvent = triggerEvent;
    m_capturePreview.trigger.event = triggerEvent;
    for (int ch = 0; ch < numChannels(); ++ch) {
        if (!(m_capturePreview.mask & (1u << ch))) continue;
        CapturePreview::buildL2Peaks(m_capturePreview.peaks[ch], m_capturePreview.peaksL2[ch]);
        const auto &samples = channel(ch).samples;
        const int available = qMin(m_capturePreview.points, samples.size());
        if (available > 0) {
            qint64 sumCode = 0;
            const qint16 *sPtr = samples.constData();
            for (int i = 0; i < available; ++i) sumCode += sPtr[i];
            m_capturePreview.meanCode[ch] = double(sumCode) / double(available);
            m_capturePreview.hasMeanCode[ch] = true;
        }
    }
    m_completedCapture = std::move(m_capturePreview);
    m_capturePreview = {};
    rebuildCaptureProcessed(true);
}

void WaveformModel::clearCapturePreview()
{
    if (!m_capturePreview.received) return;
    m_capturePreview = {};
    emit capturePreviewChanged();
}

bool WaveformModel::isChannelEnabled(int ch) const
{
    if (ch < 0 || ch >= (int)m_channels.size())
        return false;
    return m_channels[ch]->enabled;
}

bool WaveformModel::isChannelImp50Ohm(int ch) const
{
    if (ch < 0 || ch >= (int)m_channels.size())
        return false;
    return m_channels[ch]->imp50Ohm;
}

void WaveformModel::setChannelImp50Ohm(int ch, bool imp50)
{
    if (ch < 0 || ch >= (int)m_channels.size()) return;
    if (m_channels[ch]->imp50Ohm == imp50) return;
    m_channels[ch]->imp50Ohm = imp50;
    emit channelConfigChanged(ch);
}

// ========== 测量实现（保留原有静态接口并接入 ScopeDsp） ==========

bool WaveformModel::statsVoltage(int ch, double *vMin, double *vMax, double *vAvg) const
{
    if (ch < 0 || ch >= numChannels()) return false;
    const QVector<qint16> &samples = m_channels[ch]->samples;
    if (samples.isEmpty()) return false;

    const ChannelData &cd = *m_channels[ch];
    const double k = VoltageConverter::makeK(cd.rangeVpp, cd.probe, cd.cardRange);

    qint64 sum = 0;
    qint16 minVal = std::numeric_limits<qint16>::max();
    qint16 maxVal = std::numeric_limits<qint16>::min();

    for (qint16 s : samples) {
        if (s < minVal) minVal = s;
        if (s > maxVal) maxVal = s;
        sum += s;
    }

    if (vMin) *vMin = minVal * k;
    if (vMax) *vMax = maxVal * k;
    if (vAvg) *vAvg = (sum / static_cast<double>(samples.size())) * k;
    return true;
}

double WaveformModel::measureVpp(int ch) const
{
    double vmin, vmax;
    if (!statsVoltage(ch, &vmin, &vmax, nullptr)) return 0.0;
    return vmax - vmin;
}

double WaveformModel::measureVrms(int ch) const
{
    if (ch < 0 || ch >= numChannels()) return 0.0;
    const ChannelData &cd = *m_channels[ch];
    const double k = VoltageConverter::makeK(cd.rangeVpp, cd.probe, cd.cardRange);
    return rmsVoltage(cd.samples, k, cd.offsetV);
}

double WaveformModel::rmsVoltage(const QVector<qint16> &samples, double scale, double offset)
{
    if (samples.isEmpty()) return 0.0;
    double sumSq = 0.0;
    for (qint16 s : samples) {
        const double v = s * scale + offset;
        sumSq += v * v;
    }
    return std::sqrt(sumSq / samples.size());
}

double WaveformModel::estimateFrequencyHz(const QVector<qint16> &samples, double sampleRate)
{
    if (samples.size() < 4 || sampleRate <= 0.0) return 0.0;

    const auto bounds = std::minmax_element(samples.cbegin(), samples.cend());
    const double span = static_cast<double>(*bounds.second) - *bounds.first;
    if (span < 4.0) return 0.0;

    const double midpoint = (static_cast<double>(*bounds.first) + *bounds.second) / 2.0;
    const double hysteresis = qMax(1.0, span * 0.1);
    const double lowThreshold = midpoint - hysteresis;
    const double highThreshold = midpoint + hysteresis;
    bool armed = samples.first() <= lowThreshold;
    std::vector<double> risingEdges;
    risingEdges.reserve(samples.size() / 4);

    for (int i = 1; i < samples.size(); ++i) {
        const double previous = samples[i - 1];
        const double current = samples[i];
        if (!armed) {
            if (current <= lowThreshold) armed = true;
            continue;
        }
        if (previous < highThreshold && current >= highThreshold) {
            const double fraction = (highThreshold - previous) / (current - previous);
            risingEdges.push_back(static_cast<double>(i - 1) + fraction);
            armed = false;
        }
    }

    if (risingEdges.size() < 2) return 0.0;
    std::vector<double> periods;
    periods.reserve(risingEdges.size() - 1);
    for (size_t i = 1; i < risingEdges.size(); ++i)
        periods.push_back(risingEdges[i] - risingEdges[i - 1]);

    std::sort(periods.begin(), periods.end());
    const size_t middle = periods.size() / 2;
    const double median = periods.size() % 2
        ? periods[middle]
        : (periods[middle - 1] + periods[middle]) / 2.0;
    if (median <= 0.0) return 0.0;

    double periodSum = 0.0;
    int acceptedPeriods = 0;
    for (double period : periods) {
        if (period >= median * 0.8 && period <= median * 1.2) {
            periodSum += period;
            ++acceptedPeriods;
        }
    }
    if (!acceptedPeriods) return 0.0;
    return sampleRate * acceptedPeriods / periodSum;
}

double WaveformModel::measureFrequency(int ch) const
{
    if (ch < 0 || ch >= numChannels()) return 0.0;
    const QVector<qint16> &samples = m_channels[ch]->samples;
    const ChannelData &cd = *m_channels[ch];
    return estimateFrequencyHz(samples, cd.sampleRate);
}

double WaveformModel::measurePeriod(int ch) const
{
    double freq = measureFrequency(ch);
    if (freq <= 0.0) return 0.0;
    return 1.0 / freq;
}

double WaveformModel::measurePositivePulseWidth(int ch) const
{
    if (ch < 0 || ch >= numChannels()) return 0.0;
    const auto vals = recentPhysicalSamples(ch, 262144);
    const auto m = ScopeDsp::measureChannel(vals, m_channels[ch]->sampleRate);
    return m.posWidthSec;
}

double WaveformModel::measureNegativePulseWidth(int ch) const
{
    if (ch < 0 || ch >= numChannels()) return 0.0;
    const auto vals = recentPhysicalSamples(ch, 262144);
    const auto m = ScopeDsp::measureChannel(vals, m_channels[ch]->sampleRate);
    return m.negWidthSec;
}

double WaveformModel::measureDutyCycle(int ch) const
{
    if (ch < 0 || ch >= numChannels()) return 0.0;
    const auto vals = recentPhysicalSamples(ch, 262144);
    const auto m = ScopeDsp::measureChannel(vals, m_channels[ch]->sampleRate);
    return m.dutyPct;
}

WaveformModel::MeasureRow WaveformModel::computeMeasurements(int ch) const
{
    MeasureRow row;
    if (ch < 0 || ch >= numChannels()) return row;
    double rate = 0.0;
    const auto vals = recentPhysicalSamples(ch, 262144, &rate);
    const auto m = ScopeDsp::measureChannel(vals, rate > 0.0 ? rate : m_channels[ch]->sampleRate);
    row.vpp = m.vpp;
    row.vmax = m.maxV;
    row.vmin = m.minV;
    row.vavg = m.meanV;
    row.vrms = m.rmsV;
    row.frequency = m.freqHz;
    row.period = m.periodSec;
    row.posWidth = m.posWidthSec;
    row.negWidth = m.negWidthSec;
    row.duty = m.dutyPct;
    return row;
}
