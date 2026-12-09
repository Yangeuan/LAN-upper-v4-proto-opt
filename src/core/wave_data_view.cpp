#include "wave_data_view.h"

#include "scope_dsp.h"
#include "scope_simd.h"
#include "voltageconverter.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

#include <QtMath>
#include <cmath>
#include <limits>

namespace {

QVector<double> conditionSlice(const ChannelData &cd, const qint16 *raw, int count)
{
    if (!raw || count <= 0) return {};
    const ChannelConditionParams cparams = cd.conditionParams(cd.hwAcCoupled);
    return ScopeDsp::conditionSamples(raw, count, cparams);
}

QVector<double> extractRecordChannelSlice(const WaveformModel *model,
                                          const SmbReplayRecording *rec,
                                          const SmbReplaySpan &span,
                                          int ch,
                                          int off,
                                          int cnt)
{
    if (!model || !rec || cnt <= 0 || ch < 0 || ch >= span.channels.size())
        return {};
    const auto &cd = model->channel(ch);
    const auto &info = rec->info;
    const double gain = (cd.probe > 0.0 ? cd.probe : 1.0) * (cd.inverted ? -1.0 : 1.0);
    const double scale = info.channelScaleVPerLsb(ch) * gain;
    const double offset = info.channelOffsetV(ch) * gain + cd.offsetV;
    const bool gnd = (cd.coupling == CouplingMode::GND);
    const qint16 *src = span.channels.at(ch).constData() + off;
    QVector<double> phys(cnt);
    double * __restrict dst = phys.data();
    if (gnd) {
        std::fill(dst, dst + cnt, 0.0);
        return phys;
    }
    if (cd.coupling == CouplingMode::AC) {
        qint16 mn = 0, mx = 0;
        qint64 sum = 0;
        ScopeSimd::minMaxSumI16(src, cnt, mn, mx, sum);
        const double meanCode = double(sum) / double(cnt);
        ScopeSimd::convertI16ToDouble(src, dst, cnt, scale, -meanCode * scale);
    } else {
        ScopeSimd::convertI16ToDouble(src, dst, cnt, scale, offset);
    }
    if (cd.bwLimitHz > 0 && info.sampleRate > 0)
        ScopeDsp::applyLowPassInPlace(phys, double(cd.bwLimitHz), double(info.sampleRate));
    return phys;
}

} // namespace

namespace WaveDataView {

ChannelWindow extractChannels(const WaveformModel *model,
                              const WaveformWidget *plot,
                              const QList<int> &chList,
                              int padSamples,
                              int maxSamples,
                              bool preferFullStatic)
{
    ChannelWindow out;
    if (!model || !plot || chList.isEmpty() || maxSamples <= 8)
        return out;

    for (int ch : chList) {
        if (ch < 0 || ch >= model->numChannels())
            return out;
    }

    if (plot->isRecordReplay()) {
        out.isRecordReplay = true;
        const auto rec = plot->replayRecordShared();
        if (!rec || rec->info.sampleRate == 0)
            return out;
        const double rate = double(rec->info.sampleRate);
        out.sampleRate = rate;
        const bool useOverview = preferFullStatic && plot->zoomEnabled();
        const auto pr = plot->recordPointRange(useOverview
                                                   ? WaveformWidget::MeasureRange::Overview
                                                   : WaveformWidget::MeasureRange::View);
        const auto &win = (pr.end > pr.first)
            ? plot->effectiveRecordWindowForRange(useOverview, double(pr.first), double(pr.end))
            : plot->effectiveRecordWindow(useOverview);
        const quint64 pad = quint64(qMax(16, padSamples));
        const quint64 wantFirst = (pr.end > pr.first) ? (pr.first > pad ? pr.first - pad : 0) : 0;
        const quint64 wantEnd = (pr.end > pr.first) ? qMin(rec->totalPoints, pr.end + pad) : rec->totalPoints;

        bool sawBucketed = false;
        const SmbReplaySpan *bestSpan = nullptr;
        const int primaryCh = chList.first();
        for (const auto &sp : win.spans) {
            if (sp.bucketPoints > 1u) {
                sawBucketed = true;
                continue;
            }
            bool hasAll = true;
            for (int ch : chList) {
                if (ch >= sp.channels.size() || sp.channels.at(ch).isEmpty()) {
                    hasAll = false;
                    break;
                }
            }
            if (!hasAll) continue;
            const quint64 spEnd = sp.firstPoint + quint64(sp.channels.at(primaryCh).size());
            if (spEnd <= wantFirst || sp.firstPoint >= wantEnd) continue;
            if (!bestSpan || sp.channels.at(primaryCh).size() > bestSpan->channels.at(primaryCh).size())
                bestSpan = &sp;
        }
        if (!bestSpan) {
            out.overviewTooCoarse = sawBucketed;
            out.note = sawBucketed ? QStringLiteral("概览降采样区间") : QStringLiteral("当前窗口无原始样点");
            return out;
        }

        quint64 loG = qMax(bestSpan->firstPoint, wantFirst);
        quint64 hiG = qMin(bestSpan->firstPoint + quint64(bestSpan->channels.at(primaryCh).size()), wantEnd);
        for (int ch : chList)
            hiG = qMin(hiG, bestSpan->firstPoint + quint64(bestSpan->channels.at(ch).size()));
        if (hiG <= loG + 4) return out;
        if (int(hiG - loG) > maxSamples)
            hiG = loG + quint64(maxSamples);

        const int off = int(loG - bestSpan->firstPoint);
        const int cnt = int(hiG - loG);
        for (int ch : chList) {
            QVector<double> phys = extractRecordChannelSlice(model, rec.get(), *bestSpan, ch, off, cnt);
            if (phys.size() != cnt)
                return out;
            out.channels.insert(ch, std::move(phys));
        }
        out.firstPoint = loG;
        out.endPoint = hiG;
        out.baseTimeMs = double(loG) * 1000.0 / rate - plot->recordTriggerMs();
        out.ok = true;
        return out;
    }

    const auto &preview = model->capturePreview();
    const auto &completed = model->completedCapture();
    const ChannelData &cdFirst = model->channelInfo(chList.first());
    const double rate = preview.received ? preview.sampleRate
                      : (completed.received ? completed.sampleRate : cdFirst.sampleRate);
    if (rate <= 0.0) return out;
    out.sampleRate = rate;

    quint64 availablePts = 0;
    bool allStaticSources = !preview.received;
    if (preview.received) {
        availablePts = quint64(preview.received);
    } else if (completed.received) {
        availablePts = quint64(completed.points);
    } else {
        availablePts = std::numeric_limits<quint64>::max();
        for (int ch : chList) {
            const auto &cd = model->channelInfo(ch);
            if (!cd.offlineData && cd.ring && cd.ring->indexed()) {
                availablePts = qMin(availablePts, qMax(model->totalPushed(), cd.ring->endPoint()));
                allStaticSources = false;
            } else if (!cd.offlineData && cd.ring) {
                availablePts = qMin(availablePts, quint64(cd.ring->available()));
                allStaticSources = false;
            } else {
                availablePts = qMin(availablePts, quint64(cd.samples.size()));
            }
        }
        if (availablePts == std::numeric_limits<quint64>::max())
            availablePts = 0;
    }
    if (availablePts < 8) return out;

    quint64 lo = 0;
    quint64 hi = availablePts;
    if (preferFullStatic && allStaticSources && availablePts <= quint64(maxSamples)) {
        lo = 0;
        hi = availablePts;
        out.fullStaticBuffer = true;
    } else {
        const auto vr = plot->pointRange((preferFullStatic && plot->zoomEnabled())
                                             ? WaveformWidget::MeasureRange::Overview
                                             : WaveformWidget::MeasureRange::View,
                                         availablePts, rate);
        const quint64 pad = quint64(qMax(16, padSamples));
        lo = (vr.end > vr.first) ? (vr.first > pad ? vr.first - pad : 0) : 0;
        hi = (vr.end > vr.first) ? qMin(availablePts, vr.end + pad) : availablePts;
        if (hi <= lo + 4) {
            lo = 0;
            hi = qMin(availablePts, quint64(maxSamples));
        }
        if (hi - lo > quint64(maxSamples))
            hi = lo + quint64(maxSamples);
    }
    if (hi <= lo + 4) return out;
    const int cnt = int(hi - lo);

    auto extractCh = [&](int ch) -> QVector<double> {
        const auto &cd = model->channelInfo(ch);
        if (preview.received) {
            if (!cd.ring || cd.ring->available() < hi) return {};
            QVector<qint16> raw(cnt);
            cd.ring->readWindowBack(raw.data(), quint32(cnt), quint32(cd.ring->available() - hi));
            return conditionSlice(cd, raw.constData(), cnt);
        }
        if (completed.received || cd.offlineData || !cd.ring) {
            if (quint64(cd.samples.size()) < hi) return {};
            return conditionSlice(cd, cd.samples.constData() + int(lo), cnt);
        }
        if (!cd.ring->indexed()) {
            if (cd.ring->available() < hi) return {};
            QVector<qint16> raw(cnt);
            cd.ring->readWindowBack(raw.data(), quint32(cnt), quint32(availablePts - hi));
            return conditionSlice(cd, raw.constData(), cnt);
        }
        const auto spans = cd.ring->pointSpans(lo, hi);
        QVector<qint16> raw(cnt);
        int written = 0;
        for (const auto &sp : spans) {
            const int spLen = int(sp.end - sp.first);
            if (spLen <= 0 || written + spLen > cnt) break;
            const quint32 got = cd.ring->readPoints(raw.data() + written, sp);
            written += int(got);
        }
        return conditionSlice(cd, raw.constData(), written);
    };

    for (int ch : chList) {
        QVector<double> phys = extractCh(ch);
        if (phys.size() != cnt)
            return out;
        out.channels.insert(ch, std::move(phys));
    }

    out.firstPoint = lo;
    out.endPoint = hi;
    if (preview.received)
        out.baseTimeMs = (double(lo) - preview.triggerPointExact) * 1000.0 / rate;
    else if (completed.received)
        out.baseTimeMs = (double(lo) - completed.triggerPointExact) * 1000.0 / rate;
    else
        out.baseTimeMs = model->captureEndMs() + (double(lo) - double(availablePts)) * 1000.0 / rate;

    out.ok = true;
    return out;
}

QVector<DiffTraceSlice> extractVisibleDiff(const WaveformModel *model,
                                           const WaveformWidget *plot,
                                           int chA,
                                           int chB,
                                           double winEndMs,
                                           double winSpanMs)
{
    QVector<DiffTraceSlice> slices;
    if (!model || !plot || winSpanMs <= 0.0) return slices;
    if (chA < 0 || chB < 0 || chA >= model->numChannels() || chB >= model->numChannels() || chA == chB)
        return slices;

    if (plot->isRecordReplay()) {
        const auto rec = plot->replayRecordShared();
        const quint32 recRate = plot->recordSampleRate();
        if (!rec || recRate == 0) return slices;
        const double fullEndMs = plot->visibleEndMs();
        const double effOffset = plot->timeOffsetMs() + (fullEndMs - winEndMs);
        const double spanPoints = winSpanMs * recRate / 1000.0;
        const double endPoint = (plot->recordDurationMs() - effOffset) * recRate / 1000.0;
        const double firstPoint = endPoint - spanPoints;

        const auto &recWin = plot->effectiveRecordWindowForRange(false, firstPoint, endPoint);
        for (const auto &span : recWin.spans) {
            if (span.bucketPoints > 1u) continue;
            if (chA >= span.channels.size() || chB >= span.channels.size()) continue;
            const auto &sA = span.channels.at(chA);
            const auto &sB = span.channels.at(chB);
            const int avail = qMin(sA.size(), sB.size());
            if (avail < 2) continue;
            const int begin = qMax(0, int(std::floor(firstPoint - double(span.firstPoint))) - 1);
            const int end = qMin(avail, int(std::ceil(endPoint - double(span.firstPoint))) + 2);
            if (end - begin < 2) continue;
            const int cnt = end - begin;
            const QVector<double> physA = extractRecordChannelSlice(model, rec.get(), span, chA, begin, cnt);
            const QVector<double> physB = extractRecordChannelSlice(model, rec.get(), span, chB, begin, cnt);
            if (physA.size() != cnt || physB.size() != cnt) continue;
            DiffTraceSlice sl;
            sl.firstIdxExact = firstPoint - (double(span.firstPoint) + begin);
            sl.spanPts = spanPoints;
            sl.values.resize(cnt);
            double * __restrict dst = sl.values.data();
            const double * __restrict aP = physA.constData();
            const double * __restrict bP = physB.constData();
            for (int i = 0; i < cnt; ++i)
                dst[i] = aP[i] - bP[i];
            slices.append(std::move(sl));
        }
        return slices;
    }

    const ChannelData &cdA = model->channelInfo(chA);
    const ChannelData &cdB = model->channelInfo(chB);
    const auto &preview = model->capturePreview();
    const auto &completed = model->completedCapture();
    const bool hasCap = preview.received || completed.received;
    const double rate = preview.received ? preview.sampleRate
                      : (completed.received ? completed.sampleRate : cdA.sampleRate);
    if (rate <= 0.0) return slices;

    const double span = winSpanMs * rate / 1000.0;
    double left = 0.0, right = 0.0;
    int totalPts = 0;
    QVector<qint16> rawA, rawB;
    const qint16 *ptrA = nullptr;
    const qint16 *ptrB = nullptr;
    int sliceBegin = 0, sliceEnd = 0;

    if (hasCap) {
        totalPts = preview.received ? preview.points : completed.points;
        const double trigExact = preview.received ? preview.triggerPointExact : completed.triggerPointExact;
        right = trigExact + winEndMs * rate / 1000.0;
        left = right - span;
        sliceBegin = qBound(0, int(std::floor(left)) - 1, totalPts);
        sliceEnd = qBound(sliceBegin, int(std::ceil(right)) + 2, totalPts);
        if (sliceEnd - sliceBegin < 2) return slices;
        if (preview.received) {
            if (!cdA.ring || !cdB.ring) return slices;
            const quint32 avA = cdA.ring->available();
            const quint32 avB = cdB.ring->available();
            if (avA < quint32(sliceEnd) || avB < quint32(sliceEnd)) return slices;
            rawA.resize(sliceEnd - sliceBegin);
            rawB.resize(sliceEnd - sliceBegin);
            cdA.ring->readWindowBack(rawA.data(), rawA.size(), avA - quint32(sliceEnd));
            cdB.ring->readWindowBack(rawB.data(), rawB.size(), avB - quint32(sliceEnd));
            ptrA = rawA.constData();
            ptrB = rawB.constData();
        } else {
            if (cdA.samples.size() < sliceEnd || cdB.samples.size() < sliceEnd) return slices;
            ptrA = cdA.samples.constData() + sliceBegin;
            ptrB = cdB.samples.constData() + sliceBegin;
        }
    } else if (cdA.offlineData || cdB.offlineData || !cdA.ring || !cdB.ring) {
        totalPts = qMin(cdA.samples.size(), cdB.samples.size());
        if (totalPts < 2) return slices;
        right = double(totalPts) + (winEndMs - model->captureEndMs()) * rate / 1000.0;
        left = right - span;
        sliceBegin = qBound(0, int(std::floor(left)) - 1, totalPts);
        sliceEnd = qBound(sliceBegin, int(std::ceil(right)) + 2, totalPts);
        if (sliceEnd - sliceBegin < 2) return slices;
        ptrA = cdA.samples.constData() + sliceBegin;
        ptrB = cdB.samples.constData() + sliceBegin;
    } else if (cdA.ring->indexed() && cdB.ring->indexed()) {
        const quint64 endPt = qMin(cdA.ring->endPoint(), cdB.ring->endPoint());
        const quint64 firstPt = qMax(cdA.ring->firstPoint(), cdB.ring->firstPoint());
        if (endPt <= firstPt + 2) return slices;
        const double rG = double(endPt) + (winEndMs - model->captureEndMs()) * rate / 1000.0;
        const double lG = rG - span;
        const quint64 loG = quint64(qBound(double(firstPt), std::floor(lG) - 1.0, double(endPt)));
        const quint64 hiG = quint64(qBound(double(loG), std::ceil(rG) + 2.0, double(endPt)));
        if (hiG <= loG + 2) return slices;
        const int cnt = int(qMin<quint64>(hiG - loG, 262144ULL));
        auto readIdx = [&](const ChannelData &cd) {
            QVector<qint16> out(cnt);
            int written = 0;
            for (const auto &sp : cd.ring->pointSpans(loG, loG + quint64(cnt))) {
                const int spLen = int(sp.end - sp.first);
                if (spLen <= 0 || written + spLen > cnt) break;
                const quint32 got = cd.ring->readPoints(out.data() + written, sp);
                written += int(got);
            }
            out.resize(written);
            return out;
        };
        rawA = readIdx(cdA);
        rawB = readIdx(cdB);
        const int n = qMin(rawA.size(), rawB.size());
        if (n < 2) return slices;
        const QVector<double> physA = conditionSlice(cdA, rawA.constData(), n);
        const QVector<double> physB = conditionSlice(cdB, rawB.constData(), n);
        if (physA.size() != n || physB.size() != n) return slices;
        DiffTraceSlice sl;
        sl.firstIdxExact = lG - double(loG);
        sl.spanPts = span;
        sl.values.resize(n);
        double * __restrict dst = sl.values.data();
        const double * __restrict aP = physA.constData();
        const double * __restrict bP = physB.constData();
        for (int i = 0; i < n; ++i) dst[i] = aP[i] - bP[i];
        slices.append(std::move(sl));
        return slices;
    } else {
        totalPts = int(qMin(cdA.ring->available(), cdB.ring->available()));
        if (totalPts < 2) return slices;
        right = double(totalPts) + (winEndMs - model->captureEndMs()) * rate / 1000.0;
        left = right - span;
        sliceBegin = qBound(0, int(std::floor(left)) - 1, totalPts);
        sliceEnd = qBound(sliceBegin, int(std::ceil(right)) + 2, totalPts);
        if (sliceEnd - sliceBegin < 2) return slices;
        const quint32 backPts = quint32(qMax(0, totalPts - sliceEnd));
        rawA.resize(sliceEnd - sliceBegin);
        rawB.resize(sliceEnd - sliceBegin);
        cdA.ring->readWindowBack(rawA.data(), rawA.size(), backPts);
        cdB.ring->readWindowBack(rawB.data(), rawB.size(), backPts);
        ptrA = rawA.constData();
        ptrB = rawB.constData();
    }

    const int n = sliceEnd - sliceBegin;
    const QVector<double> physA = conditionSlice(cdA, ptrA, n);
    const QVector<double> physB = conditionSlice(cdB, ptrB, n);
    if (physA.size() != n || physB.size() != n) return slices;

    DiffTraceSlice sl;
    sl.firstIdxExact = left - double(sliceBegin);
    sl.spanPts = span;
    sl.values.resize(n);
    double * __restrict dst = sl.values.data();
    const double * __restrict aP = physA.constData();
    const double * __restrict bP = physB.constData();
    for (int i = 0; i < n; ++i)
        dst[i] = aP[i] - bP[i];
    slices.append(std::move(sl));
    return slices;
}

} // namespace WaveDataView
