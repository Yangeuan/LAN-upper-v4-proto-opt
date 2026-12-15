#include "waveformwidget.h"
#include "dataparser.h"
#include "frame_def.h"
#include "scope_simd.h"
#include "waveformmodel.h"
#include "wave_data_view.h"
#include "protocol.h"
#include "voltageconverter.h"

#include <QDebug>
#include <QFontMetricsF>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QLineF>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QToolTip>
#include <QWheelEvent>
#include <QtAlgorithms>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace {
const QMargins kPlotMargins(72, 30, 14, 44);

QString formatSignedAxisNumber(double v, int prec = 4)
{
    if (std::abs(v) < 1e-12)
        return QStringLiteral("0");
    const QString mag = QString::number(std::abs(v), 'g', prec);
    return (v < 0.0) ? (QString(QChar(0x2212)) + mag) : mag;
}
} // namespace

QMargins WaveformWidget::plotMargins()
{
    return kPlotMargins;
}

WaveformWidget::WaveformWidget(WaveformModel *model, QWidget *parent)
    : QWidget(parent), m_model(model)
{
    setMouseTracking(true);
    setMinimumSize(330, 210);
    setFocusPolicy(Qt::StrongFocus);
    setToolTip(QStringLiteral(
        "滚轮缩放时基，Ctrl+滚轮调节焦点通道的垂直档位；拖动左侧通道或 M1 标记调整垂直位移，拖动顶部 ▼T0 平移；中键平移，Shift+左键框选"));
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    if (m_model) {
        connect(m_model, &WaveformModel::buffersCleared, this, [this]() {
            m_offlineCondCache.clear();
            m_mathSeriesCache.values.clear();
            m_t0Cache.clear();
            invalidateTraceCache();
            clearPersistence();
            update();
        });
        connect(m_model, &WaveformModel::dataChanged, this, [this]() {
            // 释放已清空通道的离线条件缓存，避免切换/清空后驻留无用内存
            for (auto it = m_offlineCondCache.begin(); it != m_offlineCondCache.end(); ) {
                const int ch = it.key();
                if (ch < 0 || ch >= m_model->numChannels() || m_model->channelInfo(ch).samples.isEmpty())
                    it = m_offlineCondCache.erase(it);
                else
                    ++it;
            }
            invalidateTraceCache();
            if (m_persistenceMs != 0) stampPersistence(mainPlotRect());
            if (m_maskEnabled && !m_maskUpperV.isEmpty()) evaluateMaskLatestFrame();
            syncCursorsOnViewChange();
            update();
        });
        connect(m_model, &WaveformModel::capturePreviewChanged, this, [this]() {
            invalidateTraceCache();
            syncCursorsOnViewChange();
            update();
        });
        connect(m_model, &WaveformModel::processingChanged, this, [this]() {
            m_offlineCondCache.clear();
            m_t0Cache.clear();
            invalidateTraceCache();
            clearPersistence();
            syncCursorsOnViewChange();
            emit cursorStateChanged();
            update();
        });
        connect(m_model, &WaveformModel::channelDisplayChanged, this, [this](int ch) {
            // 仅显示缩放/偏置变动：绝不清除 m_offlineCondCache，保持大深度极值金字塔热缓存！
            invalidateTraceCache();
            bool affectsCursor = (ch == m_model->trigSource() || ch == m_focusChannel || m_cursorState.trackAllVisible);
            if (!affectsCursor) {
                for (const auto &g : m_cursorState.groups) {
                    if (g.mode != CursorOff && (g.sourceA == ch || g.effectiveSourceB() == ch)) {
                        affectsCursor = true;
                        break;
                    }
                }
            }
            if (affectsCursor) {
                syncCursorsOnViewChange();
                emit cursorStateChanged();
            }
            update();
        });
        connect(m_model, &WaveformModel::channelConfigChanged, this, [this](int ch) {
            m_offlineCondCache.remove(ch);
            m_t0Cache.remove(ch);
            invalidateTraceCache();
            bool affectsCursor = (ch == m_model->trigSource() || ch == m_focusChannel || m_cursorState.trackAllVisible);
            if (!affectsCursor) {
                for (const auto &g : m_cursorState.groups) {
                    if (g.mode != CursorOff && (g.sourceA == ch || g.effectiveSourceB() == ch)) {
                        affectsCursor = true;
                        break;
                    }
                }
            }
            if (affectsCursor) {
                syncCursorsOnViewChange();
                emit cursorStateChanged();
            }
            update();
        });
    }
}

QRect WaveformWidget::plotRect() const
{
    return rect().marginsRemoved(kPlotMargins);
}

QRect WaveformWidget::overviewRect() const
{
    const QRect pr = plotRect();
    if (!m_zoomEnabled || m_xyEnabled || pr.height() < 120) return QRect();
    const int oh = qMax(42, pr.height() * 22 / 100);
    return QRect(pr.left(), pr.top(), pr.width(), oh);
}

QRect WaveformWidget::mainPlotRect() const
{
    const QRect pr = plotRect();
    const QRect ov = overviewRect();
    if (!ov.isValid()) return pr;
    return QRect(pr.left(), ov.bottom() + 8, pr.width(), qMax(30, pr.bottom() - (ov.bottom() + 8)));
}

void WaveformWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    invalidateTraceCache();
    clearPersistence();
    const QRect current = mainPlotRect();
    if (!current.isValid()) return;
    ensureAllCursorGroupsInitialized();
    syncCursorsOnViewChange();
}

void WaveformWidget::setPerChannelVertical(bool enabled)
{
    if (m_perChannelVertical == enabled) return;
    m_perChannelVertical = enabled;
    invalidateTraceCache();
    clearPersistence();
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setFocusChannel(int ch)
{
    if (m_focusChannel == ch) return;
    m_focusChannel = ch;
    emit focusChannelChanged(ch);
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

double WaveformWidget::effectiveVerticalScale(int ch) const
{
    if (!m_perChannelVertical || !m_model) return m_voltPerDiv;
    if (ch >= 0 && ch < m_model->numChannels())
        return m_model->channelInfo(ch).displayVoltPerDiv;
    if (ch == WaveformModel::kMathChannelIndex)
        return qMax(0.0001, m_model->mathConfig().scalePerDiv);
    const int refSlot = ch - (WaveformModel::kMathChannelIndex + 1);
    if (refSlot >= 0 && refSlot < WaveformModel::kRefCount && m_model->refWaveform(refSlot).valid)
        return qMax(0.0001, m_model->refWaveform(refSlot).scalePerDiv);
    return m_voltPerDiv;
}

double WaveformWidget::effectiveVerticalOffset(int ch) const
{
    if (!m_perChannelVertical || !m_model) return -m_verticalOffsetV;
    if (ch >= 0 && ch < m_model->numChannels())
        return m_model->channelInfo(ch).displayOffsetV;
    if (ch == WaveformModel::kMathChannelIndex)
        return m_model->mathConfig().offsetVal;
    const int refSlot = ch - (WaveformModel::kMathChannelIndex + 1);
    if (refSlot >= 0 && refSlot < WaveformModel::kRefCount && m_model->refWaveform(refSlot).valid)
        return m_model->refWaveform(refSlot).offsetVal;
    return -m_verticalOffsetV;
}

void WaveformWidget::setZoomEnabled(bool enabled)
{
    if (m_zoomEnabled == enabled) return;
    m_zoomEnabled = enabled;
    m_zoomCenterRatio = 0.5;
    if (!m_zoomEnabled) {
        m_recordZoomWindow = {};
        m_recordZoomFirst = 0;
        m_recordZoomEnd = 0;
    }
    invalidateTraceCache();
    clearPersistence();
    emit zoomStateChanged(m_zoomEnabled, m_zoomFactor);
    refreshCursorReadouts();
    update();
}

void WaveformWidget::setZoomFactor(double factor)
{
    const double clamped = qBound(2.0, factor, 500.0);
    if (qFuzzyCompare(m_zoomFactor, clamped)) return;
    m_zoomFactor = clamped;
    invalidateTraceCache();
    emit zoomStateChanged(m_zoomEnabled, m_zoomFactor);
    refreshCursorReadouts();
    update();
}

void WaveformWidget::setTraceRenderMode(TraceRenderMode mode)
{
    if (m_traceRenderMode == mode) return;
    m_traceRenderMode = mode;
    invalidateTraceCache();
    update();
}

void WaveformWidget::setPhosphorGradingEnabled(bool enabled)
{
    if (m_phosphorGrading == enabled) return;
    m_phosphorGrading = enabled;
    invalidateTraceCache();
    update();
}

void WaveformWidget::setPersistenceMs(int ms)
{
    if (m_persistenceMs == ms) return;
    m_persistenceMs = ms;
    invalidateTraceCache();
    clearPersistence();
    if (ms != 0) m_persistenceFadeTimer.start();
    update();
}

void WaveformWidget::clearPersistence()
{
    m_persistenceImage = QImage();
    m_persistenceLogicalSize = QSize();
    m_persistenceDpr = 1.0;
    m_lastPersistedSeq = 0;
    m_persistenceFadeTimer.invalidate();
    update();
}

void WaveformWidget::setXyMode(bool enabled, int chX, int chY)
{
    m_xyEnabled = enabled;
    m_xyChX = qBound(0, chX, 31);
    m_xyChY = qBound(0, chY, 31);
    invalidateTraceCache();
    clearPersistence();
    ensureAllCursorGroupsInitialized();
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setTrackChannel(int ch)
{
    const int clamped = qBound(0, ch, 31);
    m_trackChannel = clamped;
    m_cursorState.normalize();
    CursorGroup &g = activeCursorGroupMutable();
    bool changed = (g.sourceA != clamped);
    g.sourceA = clamped;
    if (g.sameSource) {
        changed = changed || (g.sourceB != clamped);
        g.sourceB = clamped;
    }
    if (changed || g.mode == CursorTrack) {
        refreshCursorReadouts();
        emit cursorStateChanged();
        update();
    }
}

void WaveformWidget::setTriggerReferenceRatio(double ratio)
{
    m_trigRefRatio = qBound(0.05, ratio, 0.95);
}

double WaveformWidget::referenceHorizontalPositionMs() const
{
    const double r = qBound(0.05, m_trigRefRatio, 0.95);
    const double pos = (0.5 - r) * 10.0 * m_timeScaleMs;
    return (std::fabs(pos) <= 1e-9) ? 0.0 : pos;
}

void WaveformWidget::setTimeScaleMs(double ms)
{
    double anchor = 0.5;
    const double refPos = referenceHorizontalPositionMs();
    const bool atRef = !m_recordReplay &&
                       (std::fabs(m_desiredHPosMs - refPos) <= qMax(1e-8, 1e-3 * m_timeScaleMs));
    if (rollingView() && qFuzzyIsNull(m_timeOffsetMs)) {
        anchor = 1.0;
    } else if (atRef) {
        anchor = m_trigRefRatio;
    } else if (m_recordHasTrigger || (!m_recordReplay && m_model &&
               (m_model->capturePreview().received || m_model->completedCapture().received))) {
        const double span = 10.0 * m_timeScaleMs;
        const double triggerRatio = 1.0 - visibleEndMs() / span;
        if (triggerRatio >= 0.0 && triggerRatio <= 1.0) anchor = triggerRatio;
    }
    zoomTimeScale(ms, anchor);
}

double WaveformWidget::boundedTimeScale(double ms) const
{
    const double maximum = m_recordSampleRate
        ? qMax(100000.0, qMin(1000000.0, m_recordDurationMs / 10.0)) : 100000.0;
    return qBound(0.00001, ms, maximum);
}

void WaveformWidget::zoomTimeScale(double ms, double anchorRatio)
{
    const double clamped = boundedTimeScale(ms);
    if (qFuzzyCompare(clamped, m_timeScaleMs)) return;
    const double prevDur = timelineDurationMs();
    const double prevEnd = dataRightEdgeMs();
    const double oldScale = m_timeScaleMs;
    const double oldRefPos = (0.5 - m_trigRefRatio) * 10.0 * oldScale;
    const bool wasAtRef = !m_recordReplay &&
                          (std::fabs(m_desiredHPosMs - oldRefPos) <= qMax(1e-8, 1e-3 * oldScale)) &&
                          (std::fabs(anchorRatio - m_trigRefRatio) <= 1e-4);
    double idealHPos = 0.0;
    double offset = 0.0;
    if (prevDur <= 0.0) {
        if (std::fabs(m_desiredHPosMs) <= 1e-9 && std::fabs(anchorRatio - 0.5) <= 1e-4) {
            idealHPos = 0.0;
            offset = 0.0;
        } else if (wasAtRef) {
            idealHPos = (0.5 - m_trigRefRatio) * 10.0 * clamped;
            offset = -idealHPos;
        } else {
            const double oldCenter = -m_timeOffsetMs;
            const double anchorTime = oldCenter + (anchorRatio - 0.5) * 10.0 * oldScale;
            idealHPos = anchorTime + (0.5 - anchorRatio) * 10.0 * clamped;
            offset = -idealHPos;
        }
    } else {
        if (wasAtRef) {
            idealHPos = (0.5 - m_trigRefRatio) * 10.0 * clamped;
            offset = prevEnd - 0.5 * 10.0 * clamped - idealHPos;
        } else {
            const double oldEnd = prevEnd - m_timeOffsetMs;
            const double oldStart = oldEnd - 10.0 * oldScale;
            const double anchorTime = oldStart + anchorRatio * 10.0 * oldScale;
            idealHPos = anchorTime + (0.5 - anchorRatio) * 10.0 * clamped;
            offset = m_timeOffsetMs + (1.0 - anchorRatio) * 10.0 * (oldScale - clamped);
        }
    }
    m_timeScaleMs = clamped;
    m_timeOffsetMs = boundedTimeOffset(offset);
    m_desiredHPosMs = (std::fabs(idealHPos) <= 1e-9) ? 0.0 : idealHPos;
    invalidateTraceCache();
    clearPersistence();
    if (m_model) m_model->setTimeScaleMs(clamped);
    update();
    emitViewChanged();
}

void WaveformWidget::showCaptureStart()
{
    const double spanMs = 10.0 * m_timeScaleMs;
    if (m_recordReplay && m_replayRecord) {
        if (m_recordHasTrigger) {
            const double capStart = -m_recordTriggerMs;
            const double capEnd = m_recordDurationMs - m_recordTriggerMs;
            const double wantedEnd = (m_recordDurationMs >= spanMs)
                ? qBound(capStart + spanMs, 0.5 * spanMs, capEnd)
                : (0.5 * (capStart + capEnd) + 0.5 * spanMs);
            setTimeOffsetMs(capEnd - wantedEnd);
        } else {
            setTimeOffsetMs(qMax(0.0, m_recordDurationMs - spanMs));
        }
        return;
    }
    if (!m_model) return;
    const double dur = timelineDurationMs();
    if (dur > 0.0) {
        const double capEnd = dataRightEdgeMs();
        const double capStart = capEnd - dur;
        const double wantedEnd = (dur >= spanMs)
            ? qBound(capStart + spanMs, 0.5 * spanMs, capEnd)
            : (0.5 * (capStart + capEnd) + 0.5 * spanMs);
        setTimeOffsetMs(capEnd - wantedEnd);
    } else {
        setTimeOffsetMs(0.0);
    }
}

void WaveformWidget::resetHorizontalPositionToZero()
{
    m_desiredHPosMs = 0.0;
    if (m_recordReplay && m_replayRecord) {
        showCaptureStart();
        return;
    }
    setHorizontalPositionMs(0.0);
    m_desiredHPosMs = 0.0;
}

void WaveformWidget::resetHorizontalPositionToReference()
{
    if (m_recordReplay && m_replayRecord) {
        showCaptureStart();
        return;
    }
    const double refPos = referenceHorizontalPositionMs();
    setHorizontalPositionMs(refPos);
    m_desiredHPosMs = refPos;
}

void WaveformWidget::syncViewportToCapture()
{
    if (m_draggingPan || m_draggingZoomOverview) return;
    const double keepHPos = m_desiredHPosMs;
    const double span = 10.0 * m_timeScaleMs;
    const double dur = timelineDurationMs();
    double newOffset = 0.0;
    if (dur <= 0.0) {
        newOffset = boundedTimeOffset(-keepHPos);
    } else {
        const double capEnd = dataRightEdgeMs();
        const double wantedEnd = keepHPos + 0.5 * span;
        // 保持用户指定的 m_desiredHPosMs 不被旧窗口边界弹回，仅由 boundedTimeOffset 维持安全防线
        newOffset = boundedTimeOffset(capEnd - wantedEnd);
    }
    m_timeOffsetMs = newOffset;
    invalidateTraceCache();
    update();
    const double newHPos = horizontalPositionMs();
    // 亚样点触发插值抖动不会改变视窗中心位置，仅在实际视窗位置相对上次通知明显变动且非拖拽中时通知外层刷新
    if (!m_draggingT0 && std::fabs(newHPos - m_lastEmittedHPosMs) > 1e-7)
        emitViewChanged();
}

void WaveformWidget::fitReplayToWindow()
{
    if (m_recordReplay && m_replayRecord && m_recordSampleRate > 0) {
        const double targetScale = boundedTimeScale(qMax(0.00001, m_recordDurationMs / 10.0));
        const bool wasZoomed = m_zoomEnabled;
        if (wasZoomed) {
            m_zoomEnabled = false;
            m_zoomCenterRatio = 0.5;
            invalidateTraceCache();
        }
        setView(targetScale, m_voltPerDiv, 0.0, m_verticalOffsetV);
        if (wasZoomed) {
            clearPersistence();
            refreshCursorReadouts();
            emit zoomStateChanged(false, m_zoomFactor);
            update();
        }
        return;
    }
    if (!m_model) return;
    quint64 maxPts = 0;
    double rate = 0.0;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        const auto &cd = m_model->channel(ch);
        if (!cd.enabled && !(m_channelMask & (1u << ch))) continue;
        if (!cd.samples.isEmpty() && cd.sampleRate > 0.0) {
            if (quint64(cd.samples.size()) > maxPts) {
                maxPts = quint64(cd.samples.size());
                rate = cd.sampleRate;
            }
        }
    }
    if (maxPts == 0 || rate <= 0.0) return;
    const double durationMs = double(maxPts) * 1000.0 / rate;
    const double targetScale = boundedTimeScale(qMax(0.00001, durationMs / 10.0));
    const bool wasZoomed = m_zoomEnabled;
    if (wasZoomed) {
        m_zoomEnabled = false;
        m_zoomCenterRatio = 0.5;
        invalidateTraceCache();
    }
    setView(targetScale, m_voltPerDiv, 0.0, m_verticalOffsetV);
    if (wasZoomed) {
        clearPersistence();
        refreshCursorReadouts();
        emit zoomStateChanged(false, m_zoomFactor);
        update();
    }
}

void WaveformWidget::followLiveEdge()
{
    m_timeOffsetMs = 0.0;
    m_desiredHPosMs = horizontalPositionMs();
    invalidateTraceCache();
    update();
    emitViewChanged();
}

void WaveformWidget::setVerticalScale(double voltPerDiv)
{
    const double clamped = qBound(0.001, voltPerDiv, 1000000.0);
    if (m_perChannelVertical && m_model && m_focusChannel >= 0 && m_focusChannel < m_model->numChannels()) {
        m_model->setChannelDisplayScale(m_focusChannel, clamped);
    }
    if (qFuzzyCompare(clamped, m_voltPerDiv)) return;
    m_voltPerDiv = clamped;
    invalidateTraceCache();
    clearPersistence();
    update();
    emitViewChanged();
}

void WaveformWidget::setTimeOffsetMs(double offsetMs)
{
    const double clamped = boundedTimeOffset(offsetMs);
    if (std::fabs(clamped - m_timeOffsetMs) <= 1e-9) {
        m_desiredHPosMs = horizontalPositionMs();
        return;
    }
    m_timeOffsetMs = clamped;
    m_desiredHPosMs = horizontalPositionMs();
    invalidateTraceCache();
    clearPersistence();
    update();
    emitViewChanged();
}

double WaveformWidget::horizontalPositionMs() const
{
    const double span = 10.0 * m_timeScaleMs;
    if (timelineDurationMs() <= 0.0)
        return -m_timeOffsetMs;
    return visibleEndMs() - 0.5 * span;
}

void WaveformWidget::setHorizontalPositionMs(double posMs)
{
    const double span = 10.0 * m_timeScaleMs;
    if (timelineDurationMs() <= 0.0) {
        setTimeOffsetMs(std::fabs(posMs) <= 1e-12 ? 0.0 : -posMs);
    } else {
        setTimeOffsetMs(dataRightEdgeMs() - 0.5 * span - posMs);
    }
    m_desiredHPosMs = (std::fabs(posMs) <= 1e-9) ? 0.0 : posMs;
}

void WaveformWidget::setVerticalOffsetV(double offsetV)
{
    const double clamped = qBound(-1.0e6, offsetV, 1.0e6);
    if (std::fabs(clamped - m_verticalOffsetV) <= 1e-9) return;
    m_verticalOffsetV = clamped;
    invalidateTraceCache();
    clearPersistence();
    update();
    emitViewChanged();
}

void WaveformWidget::setView(double timeScaleMs, double voltPerDiv,
                             double timeOffsetMs, double voltageOffsetV)
{
    const double time = boundedTimeScale(timeScaleMs);
    const double volts = qBound(0.001, voltPerDiv, 1000000.0);
    const double voltageOffset = qBound(-1.0e6, voltageOffsetV, 1.0e6);
    const double oldTime = m_timeScaleMs;
    m_timeScaleMs = time;
    const double offset = boundedTimeOffset(timeOffsetMs);
    if (oldTime == time && m_voltPerDiv == volts && m_timeOffsetMs == offset &&
        m_verticalOffsetV == voltageOffset) {
        m_desiredHPosMs = horizontalPositionMs();
        return;
    }
    m_voltPerDiv = volts;
    m_timeOffsetMs = offset;
    m_desiredHPosMs = horizontalPositionMs();
    m_verticalOffsetV = voltageOffset;
    invalidateTraceCache();
    if (m_model) m_model->setTimeScaleMs(time);
    update();
    emitViewChanged();
}

void WaveformWidget::setReplayRecord(std::shared_ptr<const SmbReplayRecording> record, bool replayMode)
{
    m_recordReplay = replayMode;
    m_replayRecord = std::move(record);
    const auto *info = m_replayRecord ? &m_replayRecord->info : nullptr;
    m_recordSampleRate = info ? info->sampleRate : 0;
    m_recordPoints = info ? m_replayRecord->totalPoints : 0;
    m_recordHasTrigger = info && info->finite;
    m_recordHasTriggerLevel = m_recordHasTrigger && info->channelTrigger;
    if (m_recordHasTriggerLevel) m_trigLevelV = info->triggerLevelUv / 1000000.0;
    m_recordDurationMs = m_recordSampleRate ? m_recordPoints * 1000.0 / m_recordSampleRate : 0.0;
    m_recordTriggerMs = m_recordHasTrigger && m_recordSampleRate
        ? info->triggerPoint * 1000.0 / m_recordSampleRate : 0.0;
    setAccessibleName(info ? QStringLiteral("屏 %1 · 测试 %2%3")
            .arg(m_screenNumber).arg(info->recordId)
            .arg(m_replayRecord->round ? QStringLiteral(" · 触发 %1").arg(m_replayRecord->round) : QString())
        : QStringLiteral("屏 %1").arg(m_screenNumber));
    m_recordWindow = {};
    m_recordZoomWindow = {};
    m_recordZoomFirst = 0;
    m_recordZoomEnd = 0;
    ++m_recordWindowSeq;
    m_offlineCondCache.clear();
    m_t0Cache.clear();
    m_timeOffsetMs = 0;
    invalidateTraceCache();
    clearPersistence();
    update();
}

void WaveformWidget::updateReplayRecordMetadata(std::shared_ptr<const SmbReplayRecording> record)
{
    if (!m_recordReplay) return;
    m_replayRecord = std::move(record);
    update();
}

void WaveformWidget::setRecordWindow(SmbReplayWindow window)
{
    m_recordWindow = std::move(window);
    ++m_recordWindowSeq;
    invalidateTraceCache();
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setRecordZoomWindow(SmbReplayWindow window, quint64 firstPoint, quint64 endPoint)
{
    m_recordZoomWindow = std::move(window);
    if (endPoint > firstPoint) {
        m_recordZoomFirst = firstPoint;
        m_recordZoomEnd = endPoint;
    } else if (!m_recordZoomWindow.spans.isEmpty()) {
        quint64 mn = m_recordZoomWindow.spans.first().firstPoint;
        quint64 mx = mn + m_recordZoomWindow.spans.first().pointCount;
        for (const auto &sp : m_recordZoomWindow.spans) {
            mn = qMin(mn, sp.firstPoint);
            mx = qMax(mx, sp.firstPoint + sp.pointCount);
        }
        m_recordZoomFirst = mn;
        m_recordZoomEnd = mx;
    } else {
        m_recordZoomFirst = 0;
        m_recordZoomEnd = 0;
    }
    ++m_recordWindowSeq;
    invalidateTraceCache();
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

const SmbReplayWindow &WaveformWidget::effectiveRecordWindow(bool overview) const
{
    if (!overview && m_zoomEnabled && !m_recordZoomWindow.spans.isEmpty())
        return m_recordZoomWindow;
    return m_recordWindow;
}

const SmbReplayWindow &WaveformWidget::effectiveRecordWindowForRange(bool overview, double firstPt, double endPt) const
{
    if (!overview && m_zoomEnabled && m_recordZoomEnd > m_recordZoomFirst) {
        const double span = qMax(1.0, endPt - firstPt);
        const double tol = 0.05 * span + 2.0;
        if (double(m_recordZoomFirst) <= firstPt + tol && double(m_recordZoomEnd) >= endPt - tol)
            return m_recordZoomWindow;
    }
    return m_recordWindow;
}

void WaveformWidget::effectiveWindowBounds(double &leftEndMs, double &spanMs, bool overview) const
{
    const double fullEndMs = visibleEndMs();
    const double fullSpanMs = 10.0 * m_timeScaleMs;
    if (!m_zoomEnabled || overview) {
        leftEndMs = fullEndMs;
        spanMs = fullSpanMs;
        return;
    }
    const double zoomedSpan = fullSpanMs / qMax(1.0, m_zoomFactor);
    const double halfZoom = 0.5 * zoomedSpan;
    const double fullStartMs = fullEndMs - fullSpanMs;
    const double centerMs = qBound(fullStartMs + halfZoom,
                                   fullStartMs + m_zoomCenterRatio * fullSpanMs,
                                   fullEndMs - halfZoom);
    spanMs = zoomedSpan;
    leftEndMs = centerMs + halfZoom;
}

quint64 WaveformWidget::recentMeasurePointCount(double rate)
{
    // 保持与 1 MHz 下 10,000 点 (= 10 ms) 一致的最近时间窗，避免高采样率下固定 10,000 点
    // 导致低频信号不足两个周期而无法计算频率/周期；上限 1M 点（125 MHz 约 8.39 ms），兼顾实时性能。
    constexpr quint64 kMinPoints = 10000ULL;
    constexpr quint64 kMaxPoints = 1048576ULL;
    if (!(rate > 0.0) || !std::isfinite(rate)) return kMinPoints;
    const double want = std::round(rate * 0.01);
    if (!(want > double(kMinPoints))) return kMinPoints;
    if (want >= double(kMaxPoints)) return kMaxPoints;
    return quint64(want);
}

WaveformWidget::PointRange WaveformWidget::pointRange(MeasureRange range, quint64 end, double rate) const
{
    if (range == MeasureRange::Whole) return {0, end};
    if (range == MeasureRange::Recent) {
        const quint64 recentPts = recentMeasurePointCount(rate);
        return {end - qMin(end, recentPts), end};
    }
    const CursorGroup &g = activeCursorGroup();
    if (range == MeasureRange::Cursors && (!m_cursorOverlayEnabled || !g.showsX() || m_xyEnabled))
        return {};
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, range == MeasureRange::Overview);
    const double dataEndMs = dataRightEdgeMs();
    const double right = double(end) + (winEndMs - dataEndMs) * rate / 1000.0;
    const double width = winSpanMs * rate / 1000.0;
    const double left = right - width;
    double a = left;
    double b = right;
    if (range == MeasureRange::Cursors) {
        if (winSpanMs <= 0.0) return {};
        const double winStartMs = winEndMs - winSpanMs;
        double t1 = g.timeAMs;
        double t2 = g.timeBMs;
        if (!g.timeInitialized) {
            t1 = winStartMs + qBound(0.0, g.screenRatioXA, 1.0) * winSpanMs;
            t2 = winStartMs + qBound(0.0, g.screenRatioXB, 1.0) * winSpanMs;
        }
        const double r1 = (t1 - winStartMs) / winSpanMs;
        const double r2 = (t2 - winStartMs) / winSpanMs;
        a = left + width * qMin(r1, r2);
        b = left + width * qMax(r1, r2);
    }
    if (b <= a) return {};
    return {quint64(qBound(0.0, std::floor(a), double(end))),
            quint64(qBound(0.0, std::ceil(b), double(end)))};
}

WaveformWidget::PointRange WaveformWidget::pointRangeBetweenCursors(
    const CursorRef &startRef, const CursorRef &endRef, quint64 end, double rate) const
{
    if (!startRef.isValid() || !endRef.isValid())
        return pointRange(MeasureRange::Cursors, end, rate);
    if (!m_cursorOverlayEnabled || m_xyEnabled || rate <= 0.0 || end == 0)
        return {};
    ActiveTimeCursorInfo infoA, infoB;
    if (!resolveTimeCursor(startRef, &infoA) || !resolveTimeCursor(endRef, &infoB))
        return {};
    const double tMin = qMin(infoA.timeMs, infoB.timeMs);
    const double tMax = qMax(infoA.timeMs, infoB.timeMs);
    if (tMax <= tMin) return {};
    const double dataEndMs = dataRightEdgeMs();
    const double a = double(end) + (tMin - dataEndMs) * rate / 1000.0;
    const double b = double(end) + (tMax - dataEndMs) * rate / 1000.0;
    if (b <= a) return {};
    return {quint64(qBound(0.0, std::floor(a), double(end))),
            quint64(qBound(0.0, std::ceil(b), double(end)))};
}

WaveformWidget::PointRange WaveformWidget::recordPointRange(MeasureRange range) const
{
    return pointRange(range, m_recordPoints, m_recordSampleRate);
}

WaveformWidget::PointRange WaveformWidget::recordPointRangeBetweenCursors(
    const CursorRef &startRef, const CursorRef &endRef) const
{
    return pointRangeBetweenCursors(startRef, endRef, m_recordPoints, m_recordSampleRate);
}

WaveformWidget::PointRange WaveformWidget::fullRecordPointRange() const
{
    if (!m_recordReplay || !m_replayRecord || m_recordSampleRate == 0) return {};
    const double rate = double(m_recordSampleRate);
    const double right = double(m_recordPoints) - m_timeOffsetMs * rate / 1000.0;
    const double width = (10.0 * m_timeScaleMs) * rate / 1000.0;
    const double left = right - width;
    if (right <= left || right <= 0.0 || left >= double(m_recordPoints)) return {};
    return {quint64(qBound(0.0, std::floor(left), double(m_recordPoints))),
            quint64(qBound(0.0, std::ceil(right), double(m_recordPoints)))};
}

WaveformWidget::PointRange WaveformWidget::zoomRecordPointRange() const
{
    if (!m_recordReplay || !m_replayRecord || m_recordSampleRate == 0 || !m_zoomEnabled) return {};
    const PointRange r = recordPointRange(MeasureRange::View);
    if (r.end <= r.first) return {};
    // 两端各扩 2 个样点以保证边界连线不裁切
    const quint64 first = (r.first > 2ULL) ? (r.first - 2ULL) : 0ULL;
    const quint64 end = qMin<quint64>(m_recordPoints, r.end + 2ULL);
    return {first, end};
}

QVector<double> WaveformWidget::visibleRecordPhysicalSamples(int ch, int maxPoints,
                                                               double *outRate,
                                                               bool *outBucketed,
                                                               bool contiguousOnly) const
{
    if (outRate) *outRate = 0.0;
    if (outBucketed) *outBucketed = false;
    if (!m_recordReplay || !m_replayRecord || !m_model || m_recordSampleRate == 0 ||
        ch < 0 || ch >= m_model->numChannels())
        return {};
    if (outRate) *outRate = double(m_recordSampleRate);

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double fullEndMs = visibleEndMs();
    const double effOffset = m_timeOffsetMs + (fullEndMs - winEndMs);
    const double spanPoints = winSpanMs * m_recordSampleRate / 1000.0;
    const double endPoint = (m_recordDurationMs - effOffset) * m_recordSampleRate / 1000.0;
    const double firstPoint = endPoint - spanPoints;

    const auto &channel = m_model->channel(ch);
    const auto &info = m_replayRecord->info;
    const double gain = (channel.probe > 0 ? channel.probe : 1.0) * (channel.inverted ? -1.0 : 1.0);
    const double adcScale = info.channelScaleVPerLsb(ch) * gain;
    const double adcOffset = info.channelOffsetV(ch) * gain;
    const bool grounded = (channel.coupling == CouplingMode::GND);

    QVector<double> out;
    QVector<double> best;
    quint64 nextPoint = 0;
    bool sawRaw = false;
    bool sawBucketed = false;
    const auto &activeRecWin = effectiveRecordWindowForRange(false, firstPoint, endPoint);
    for (const auto &span : activeRecWin.spans) {
        if (ch >= span.channels.size()) continue;
        const auto &samples = span.channels.at(ch);
        if (samples.isEmpty()) continue;
        if (span.bucketPoints > 1u) {
            sawBucketed = true;
            if (outBucketed) continue;
            const int totalBuckets = samples.size() / 2;
            const double bPts = double(span.bucketPoints);
            const int beginB = int(qBound(0.0, std::floor((firstPoint - double(span.firstPoint)) / bPts), double(totalBuckets)));
            const int endB = int(qBound(0.0, std::ceil((endPoint - double(span.firstPoint)) / bPts), double(totalBuckets)));
            for (int b = beginB; b < endB && out.size() < maxPoints; ++b) {
                const double mid = 0.5 * (double(samples.at(b * 2)) + double(samples.at(b * 2 + 1)));
                out.append(grounded ? 0.0 : mid * adcScale + adcOffset);
            }
            continue;
        }
        sawRaw = true;
        const int begin = int(qBound(0.0, std::floor(firstPoint - double(span.firstPoint)), double(samples.size())));
        const int end = int(qBound(0.0, std::ceil(endPoint - double(span.firstPoint)), double(samples.size())));
        if (begin >= end) continue;
        if (contiguousOnly && !out.isEmpty() && span.firstPoint + quint64(begin) != nextPoint) {
            if (out.size() > best.size()) best.swap(out);
            out.clear();
        }
        const int limitEnd = qMin(end, begin + (maxPoints - out.size()));
        for (int i = begin; i < limitEnd; ++i)
            out.append(grounded ? 0.0 : double(samples.at(i)) * adcScale + adcOffset);
        nextPoint = span.firstPoint + quint64(limitEnd);
        if (out.size() >= maxPoints) break;
    }
    if (!sawRaw && sawBucketed && outBucketed) {
        *outBucketed = true;
        return {};
    }
    return best.size() > out.size() ? best : out;
}

void WaveformWidget::emitViewChanged()
{
    m_lastEmittedHPosMs = horizontalPositionMs();
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    emit viewChanged(m_timeScaleMs, m_voltPerDiv, m_timeOffsetMs, m_verticalOffsetV);
}

void WaveformWidget::setChannelVisible(int ch, bool visible)
{
    if (ch < 0 || ch >= 32) return;
    const quint32 bit = (1u << ch);
    const quint32 nm  = visible ? (m_channelMask | bit) : (m_channelMask & ~bit);
    if (nm == m_channelMask) return;
    m_channelMask = nm;
    if (visible) m_focusChannel = ch;
    if (m_model) m_model->setChannelVisible(ch, visible);
    invalidateTraceCache();
    clearPersistence();
    emit cursorStateChanged();
    update();
    emit channelMaskChanged(m_channelMask);
}

void WaveformWidget::setChannelMask(quint32 mask)
{
    if (mask == m_channelMask) return;
    m_channelMask = mask;
    if (!(mask & (1u << qBound(0, m_focusChannel, 31))) && mask != 0)
        m_focusChannel = qCountTrailingZeroBits(mask);
    invalidateTraceCache();
    clearPersistence();
    emit cursorStateChanged();
    update();
}

QList<int> WaveformWidget::selectedChannels() const
{
    QList<int> list;
    for (int i = 0; i < 32; ++i)
        if (m_channelMask & (1u << i)) list.append(i);
    return list;
}

void WaveformWidget::setChannelLabelMode(ChannelLabelMode mode)
{
    const int clamped = qBound(0, static_cast<int>(mode), 2);
    const auto normalized = static_cast<ChannelLabelMode>(clamped);
    if (m_channelLabelMode == normalized) return;
    m_channelLabelMode = normalized;
    emit channelLabelModeChanged(m_channelLabelMode);
    update();
}

void WaveformWidget::cycleChannelLabelMode()
{
    const auto next = static_cast<ChannelLabelMode>((static_cast<int>(m_channelLabelMode) + 1) % 3);
    setChannelLabelMode(next);
}

QString WaveformWidget::channelAlias(int ch) const
{
    const QString defaultCh = QStringLiteral("CH%1").arg(ch);
    // 存储回放模式下优先读本屏绑定的记录通道名，避免多屏回放不同记录时互相串名
    if (m_recordReplay && m_replayRecord && ch >= 0 && ch < 32) {
        const QString recName = m_replayRecord->info.channelNames[size_t(ch)].trimmed();
        if (!recName.isEmpty() && recName.compare(defaultCh, Qt::CaseInsensitive) != 0)
            return recName;
        return QString();
    }
    if (m_model && ch >= 0 && ch < m_model->numChannels()) {
        const QString modelAlias = m_model->channelInfo(ch).alias.trimmed();
        if (!modelAlias.isEmpty() && modelAlias.compare(defaultCh, Qt::CaseInsensitive) != 0)
            return modelAlias;
    }
    return QString();
}

QString WaveformWidget::formatAnalogChannelLabel(int ch) const
{
    const QString chTag = QStringLiteral("CH%1").arg(ch);
    const QString alias = channelAlias(ch);
    switch (m_channelLabelMode) {
    case ChannelLabelNameOnly:
        return alias.isEmpty() ? chTag : alias;
    case ChannelLabelChOnly:
        return chTag;
    case ChannelLabelBoth:
    default:
        return alias.isEmpty() ? chTag : QStringLiteral("%1 %2").arg(chTag, alias);
    }
}

QString WaveformWidget::formatSourceLabel(int src) const
{
    if (src >= 0 && src < WaveformModel::kMathChannelIndex)
        return formatAnalogChannelLabel(src);
    return cursorSourceLabel(src);
}

double WaveformWidget::cursorRatioX(int cursorId) const
{
    const QRect pr = m_xyEnabled ? xyPlotSquare(mainPlotRect()) : mainPlotRect();
    const CursorGroup &g = activeCursorGroup();
    if (pr.width() <= 1) return (cursorId == 1) ? g.screenRatioXA : g.screenRatioXB;
    if (m_xyEnabled) {
        if (!g.xyInitialized) return (cursorId == 1) ? g.screenRatioXA : g.screenRatioXB;
        const double val = (cursorId == 1) ? g.xyXA : g.xyXB;
        const double x = xyValueToX(m_xyChX, val, pr);
        return (x - pr.left()) / double(pr.width() - 1);
    }
    if (!g.timeInitialized) return (cursorId == 1) ? g.screenRatioXA : g.screenRatioXB;
    const double x = timeMsToX((cursorId == 1) ? g.timeAMs : g.timeBMs, pr);
    return (x - pr.left()) / double(pr.width() - 1);
}

double WaveformWidget::cursorRatioY(int cursorId) const
{
    const QRect pr = m_xyEnabled ? xyPlotSquare(mainPlotRect()) : mainPlotRect();
    const CursorGroup &g = activeCursorGroup();
    if (pr.height() <= 1) return (cursorId == 1) ? g.screenRatioYA : g.screenRatioYB;
    if (m_xyEnabled) {
        if (!g.xyInitialized) return (cursorId == 1) ? g.screenRatioYA : g.screenRatioYB;
        const double val = (cursorId == 1) ? g.xyYA : g.xyYB;
        const double y = xyValueToY(m_xyChY, val, pr);
        return (pr.center().y() - y) / (double(pr.height()) / 2.0);
    }
    if (!g.voltInitialized) return (cursorId == 1) ? g.screenRatioYA : g.screenRatioYB;
    const int src = (cursorId == 1) ? g.sourceA : g.effectiveSourceB();
    const double val = (cursorId == 1) ? g.voltA : g.voltB;
    const double y = voltageToYForChannel(src, val, pr);
    return (pr.center().y() - y) / (double(pr.height()) / 2.0);
}

void WaveformWidget::setCursorRatioX(int cursorId, double ratio)
{
    if (ratio < 0.0) return;
    moveCursorX(cursorId, ratio);
}

void WaveformWidget::setCursorRatioY(int cursorId, double ratio)
{
    if (ratio < -1.0 || ratio > 1.0) return;
    moveCursorY(cursorId, ratio);
}

void WaveformWidget::restoreCursorRatios(const std::array<double, 2> &x,
                                         const std::array<double, 2> &y)
{
    const bool prev = m_suppressSync;
    m_suppressSync = true;
    for (int i = 0; i < 2; ++i) {
        if (x[i] >= 0.0) setCursorRatioX(i + 1, x[i]);
        if (y[i] >= -1.0 && y[i] <= 1.0) setCursorRatioY(i + 1, y[i]);
    }
    m_suppressSync = prev;
}

void WaveformWidget::setCursorPixelX(int cursorId, int x)
{
    const QRect pr = m_xyEnabled ? xyPlotSquare(mainPlotRect()) : mainPlotRect();
    if (pr.width() <= 1) return;
    const int cx = qBound(pr.left(), x, pr.right());
    const double ratio = double(cx - pr.left()) / double(pr.width() - 1);
    const bool prev = m_suppressSync;
    m_suppressSync = true;
    moveCursorX(cursorId, ratio);
    m_suppressSync = prev;
}

void WaveformWidget::setCursorPixelY(int cursorId, int y)
{
    const QRect pr = m_xyEnabled ? xyPlotSquare(mainPlotRect()) : mainPlotRect();
    if (pr.height() <= 1) return;
    const int cy = qBound(pr.top(), y, pr.bottom());
    const double ratio = (pr.center().y() - cy) / (double(pr.height()) / 2.0);
    const bool prev = m_suppressSync;
    m_suppressSync = true;
    moveCursorY(cursorId, ratio);
    m_suppressSync = prev;
}

// ============================================================================
// 绘制主入口
// ============================================================================
bool WaveformWidget::event(QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(event);
        if (!m_tBadgeRect.isNull() && m_tBadgeRect.contains(help->pos())) {
            QToolTip::showText(help->globalPos(),
                               QStringLiteral("点击打开触发与采集参数面板"),
                               this, m_tBadgeRect);
            return true;
        }
        if (!m_hBadgeRect.isNull() && m_hBadgeRect.contains(help->pos())) {
            QToolTip::showText(help->globalPos(),
                               QStringLiteral("单击输入精确水平时基 / 位移；滚轮直接缩放水平时基 (H)"),
                               this, m_hBadgeRect);
            return true;
        }
        if (!m_vBadgeRect.isNull() && m_vBadgeRect.contains(help->pos())) {
            QToolTip::showText(help->globalPos(),
                               QStringLiteral("共轴模式统一垂直刻度\n单击输入精确 V/div 与偏置；滚轮调 V/div，Shift+滚轮调垂直偏置"),
                               this, m_vBadgeRect);
            return true;
        }
        if (!m_labelModeRect.isNull() && m_labelModeRect.contains(help->pos())) {
            const QString modeDesc = (m_channelLabelMode == ChannelLabelNameOnly)
                ? QStringLiteral("仅显示名称（无别名时回退 CH 号）")
                : (m_channelLabelMode == ChannelLabelChOnly)
                    ? QStringLiteral("仅显示 CH 号")
                    : QStringLiteral("名称 + CH 号一起显示");
            QToolTip::showText(
                help->globalPos(),
                QStringLiteral("通道名称/号显示（当前：%1）\n单击切换：仅名称 → 仅 CH 号 → 一起显示").arg(modeDesc),
                this, m_labelModeRect);
            return true;
        }
        for (const auto &hit : m_badgeHits) {
            if (hit.rect.contains(help->pos()) && hit.ch >= 0) {
                const QString alias = (hit.ch < WaveformModel::kMathChannelIndex) ? channelAlias(hit.ch) : QString();
                const QString head = (hit.ch < WaveformModel::kMathChannelIndex)
                    ? (alias.isEmpty() ? QStringLiteral("CH%1").arg(hit.ch)
                                       : QStringLiteral("CH%1 · %2").arg(hit.ch).arg(alias))
                    : QString();
                const QString action = m_recordReplay
                    ? QStringLiteral("单击切换显示/隐藏；滚轮调 V/div；Shift+滚轮调垂直偏置；双击打开通道设置")
                    : QStringLiteral("单击设为焦点通道；滚轮调 V/div；Shift+滚轮调垂直偏置；双击打开通道设置");
                const QString tip = head.isEmpty() ? action : QStringLiteral("%1\n%2").arg(head, action);
                QToolTip::showText(help->globalPos(), tip, this, hit.rect);
                return true;
            }
        }
        for (auto hit = m_baselineHits.crbegin(); hit != m_baselineHits.crend(); ++hit) {
            if (hit->rect.contains(help->pos()) && hit->ch >= 0 && hit->ch < WaveformModel::kMathChannelIndex) {
                const QString alias = channelAlias(hit->ch);
                const QString fullName = alias.isEmpty()
                    ? QStringLiteral("CH%1").arg(hit->ch)
                    : QStringLiteral("CH%1 · %2").arg(hit->ch).arg(alias);
                QToolTip::showText(
                    help->globalPos(),
                    QStringLiteral("%1 零位基线\n上下拖动调整偏置，双击归零").arg(fullName),
                    this, hit->rect);
                return true;
            }
        }
        if (!m_badgeOverflowText.isEmpty() && m_badgeOverflowRect.contains(help->pos())) {
            QToolTip::showText(help->globalPos(), m_badgeOverflowText, this, m_badgeOverflowRect);
            return true;
        }
        for (const auto &sp : m_spiHits) {
            if (sp.rect.contains(help->pos())) {
                const QString tip = spiTooltipText(sp.wordIndex);
                if (!tip.isEmpty()) {
                    QToolTip::showText(help->globalPos(), tip, this, sp.rect);
                    return true;
                }
                break;
            }
        }
        for (const auto &sh : m_serialHits) {
            if (sh.rect.contains(help->pos())) {
                const QString tip = serialTooltipText(sh.frameIndex);
                if (!tip.isEmpty()) {
                    QToolTip::showText(help->globalPos(), tip, this, sh.rect);
                    return true;
                }
                break;
            }
        }
        for (const auto &bh : m_busHits) {
            if (bh.rect.contains(help->pos())) {
                const QString tip = busTooltipText(bh.frameIndex);
                if (!tip.isEmpty()) {
                    QToolTip::showText(help->globalPos(), tip, this, bh.rect);
                    return true;
                }
                break;
            }
        }
    }
    return QWidget::event(event);
}

void WaveformWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    p.fillRect(rect(), QColor(0x08, 0x0C, 0x14));

    // 顶部屏状态栏（28px 仪器风格：状态胶囊 + 屏号/采样率摘要 + 交互式 H/T 胶囊）
    const QRect headerBar(1, 1, width() - 2, 27);
    if (m_active) {
        QLinearGradient hdrGrad(headerBar.topLeft(), headerBar.bottomLeft());
        hdrGrad.setColorAt(0.0, QColor(0x10, 0x20, 0x33));
        hdrGrad.setColorAt(1.0, QColor(0x0A, 0x15, 0x23));
        p.fillRect(headerBar, hdrGrad);
        p.setPen(QPen(QColor(0x1D, 0x4E, 0x6E), 1));
        p.drawLine(headerBar.left(), headerBar.bottom(), headerBar.right(), headerBar.bottom());
    } else {
        p.fillRect(headerBar, QColor(0x0A, 0x11, 0x1B));
        p.setPen(QPen(QColor(0x1B, 0x28, 0x39), 1));
        p.drawLine(headerBar.left(), headerBar.bottom(), headerBar.right(), headerBar.bottom());
    }

    // 外围选中边框
    p.setBrush(Qt::NoBrush);
    if (m_active) {
        p.setPen(QPen(QColor(0x38, 0xBD, 0xF8, 42), 1));
        p.drawRect(rect().adjusted(2, 2, -3, -3));
        p.setPen(QPen(QColor(0x28, 0xB8, 0xEC), 1.5));
        p.drawRect(rect().adjusted(1, 1, -2, -2));
    } else {
        p.setPen(QPen(QColor(0x1F, 0x2D, 0x3F), 1));
        p.drawRect(rect().adjusted(0, 0, -1, -1));
    }

    m_hBadgeRect = QRect();
    m_vBadgeRect = QRect();
    m_tBadgeRect = QRect();
    m_labelModeRect = QRect();
    m_addChannelHitRect = QRect();
    m_demoStartHitRect = QRect();
    m_maskBadgeHitRect = QRect();

    // 左侧状态胶囊 + 标题
    QString stateTxt = QStringLiteral("已停止");
    QColor stateFg(0x94, 0xA3, 0xB8);
    QColor stateBg(0x13, 0x1D, 0x2B);
    QColor stateBd(0x2D, 0x3E, 0x54);
    if (m_recordReplay) {
        stateTxt = m_replayRecord ? QStringLiteral("回放") : QStringLiteral("空闲");
        stateFg = m_replayRecord ? QColor(0x38, 0xBD, 0xF8) : QColor(0x7E, 0x93, 0xAA);
        stateBg = m_replayRecord ? QColor(0x0D, 0x25, 0x38) : QColor(0x13, 0x1D, 0x2B);
        stateBd = m_replayRecord ? QColor(0x21, 0x67, 0x8E) : QColor(0x2D, 0x3E, 0x54);
    } else if (m_model && m_model->isRunning()) {
        const QString ts = m_model->trigStateText();
        if (ts == QStringLiteral("WAIT") || ts == QStringLiteral("等待触发")) {
            stateTxt = QStringLiteral("等待触发");
            stateFg = QColor(0xFB, 0xBF, 0x24);
            stateBg = QColor(0x2B, 0x20, 0x0E);
            stateBd = QColor(0x7A, 0x56, 0x1B);
        } else {
            stateTxt = QStringLiteral("运行中");
            stateFg = QColor(0x34, 0xD3, 0x99);
            stateBg = QColor(0x0D, 0x2A, 0x20);
            stateBd = QColor(0x1E, 0x70, 0x52);
        }
    }

    QFont uiFont = p.font();
    uiFont.setPixelSize(11);
    uiFont.setBold(true);
    p.setFont(uiFont);
    int leftX = 8;
    {
        const int sw = p.fontMetrics().horizontalAdvance(stateTxt) + 20;
        const QRect statePill(leftX, 5, sw, 19);
        p.setPen(QPen(stateBd, 1));
        p.setBrush(stateBg);
        p.drawRoundedRect(statePill, 4, 4);
        p.setPen(Qt::NoPen);
        p.setBrush(stateFg);
        p.drawEllipse(QPointF(leftX + 8.0, statePill.center().y() + 0.5), 3.0, 3.0);
        p.setPen(stateFg);
        p.drawText(statePill.adjusted(13, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft, stateTxt);
        leftX += sw + 8;
    }

    // 右侧胶囊先绘制（右到左），以便左侧标题准确省略不重叠
    QFont monoFont(QStringLiteral("Consolas"));
    monoFont.setPixelSize(11);
    monoFont.setBold(false);
    int rightBadgeX = width() - 8;
    auto drawTopPill = [&](const QString &text, const QColor &fg, const QColor &bg,
                           const QColor &bd, bool useMono, QRect *outRect = nullptr) {
        if (text.isEmpty()) return;
        p.setFont(useMono ? monoFont : uiFont);
        const int w = p.fontMetrics().horizontalAdvance(text) + 14;
        if (rightBadgeX - w < leftX + 68) return;
        const QRect pill(rightBadgeX - w, 5, w, 19);
        p.setPen(QPen(bd, 1));
        p.setBrush(bg);
        p.drawRoundedRect(pill, 4, 4);
        p.setPen(fg);
        p.drawText(pill, Qt::AlignCenter, text);
        if (outRect) *outRect = pill;
        rightBadgeX -= (w + 6);
    };

    // 交互式 T（触发）胶囊（仅实时态显示，点击直达触发设置面板）
    if (!m_recordReplay && m_model) {
        QString tText;
        if (m_model->trigMode() == TrigMode::Software) {
            tText = QStringLiteral("T 软件触发");
        } else {
            const int src = qBound(0, m_model->trigSource(), qMax(0, m_model->numChannels() - 1));
            const QString edge = (m_model->trigMode() == TrigMode::PulseWidth)
                ? (m_model->trigEdge() == TrigEdge::Falling ? QStringLiteral("-脉") : QStringLiteral("+脉"))
                : (m_model->trigEdge() == TrigEdge::Falling ? QStringLiteral("↓") : QStringLiteral("↑"));
            const QString unit = (src < m_model->numChannels()) ? m_model->channel(src).unit : QStringLiteral("V");
            tText = QStringLiteral("T %1 %2 %3 %4")
                        .arg(formatAnalogChannelLabel(src), edge)
                        .arg(m_trigLevelV, 0, 'f', 3).arg(unit);
        }
        drawTopPill(tText, QColor(0xFB, 0xBF, 0x24), QColor(0x23, 0x1A, 0x0E),
                    QColor(0x6C, 0x4E, 0x1D), true, &m_tBadgeRect);
    }

    // 交互式 H（时基与水平位移）胶囊（单击弹出数值设置，滚轮调时基）
    {
        const QString hScaleStr = ScopeDsp::formatSiValue(m_timeScaleMs / 1000.0, QStringLiteral("s"), 3);
        const double hPosMs = horizontalPositionMs();
        QString hText = QStringLiteral("H %1/div").arg(hScaleStr);
        if (std::abs(hPosMs) >= 1e-6) {
            hText += QStringLiteral(" · %1%2")
                         .arg(hPosMs > 0.0 ? QStringLiteral("+") : QString())
                         .arg(ScopeDsp::formatSiValue(hPosMs / 1000.0, QStringLiteral("s"), 3));
        }
        drawTopPill(hText,
                    m_hoverHBadge ? QColor(0xE0, 0xF7, 0xFF) : QColor(0x7D, 0xD3, 0xFC),
                    m_hoverHBadge ? QColor(0x14, 0x35, 0x52) : QColor(0x0E, 0x21, 0x33),
                    m_hoverHBadge ? QColor(0x38, 0xBD, 0xF8) : QColor(0x22, 0x5B, 0x7D),
                    true, &m_hBadgeRect);
    }

    // 共轴模式下展示交互式 V（统一垂直档位/偏置）胶囊，单击直达数值输入
    if (!m_perChannelVertical) {
        const QString vUnit = (m_model && m_focusChannel >= 0 && m_focusChannel < m_model->numChannels())
            ? m_model->channelInfo(m_focusChannel).unit : QStringLiteral("V");
        QString vText = QStringLiteral("V 共轴 %1/div")
                            .arg(ScopeDsp::formatSiValue(m_voltPerDiv, vUnit, 3));
        const double vOff = -m_verticalOffsetV;
        if (std::abs(vOff) >= 0.0005) {
            vText += QStringLiteral(" · %1%2")
                         .arg(vOff > 0.0 ? QStringLiteral("+") : QString())
                         .arg(ScopeDsp::formatSiValue(vOff, vUnit, 3));
        }
        drawTopPill(vText,
                    m_hoverVBadge ? QColor(0xE6, 0xFF, 0xF6) : QColor(0x6E, 0xE7, 0xB7),
                    m_hoverVBadge ? QColor(0x12, 0x3A, 0x2F) : QColor(0x0B, 0x26, 0x20),
                    m_hoverVBadge ? QColor(0x34, 0xD3, 0x99) : QColor(0x1F, 0x6B, 0x56),
                    true, &m_vBadgeRect);
    }

    // 交互式「通道名称/号」三态切换胶囊（紧邻 H/T 胶囊：仅名称 → 仅CH → 名称+CH）
    {
        QFont pillFont(QStringLiteral("Microsoft YaHei UI"));
        pillFont.setPixelSize(10);
        pillFont.setBold(true);
        p.setFont(pillFont);

        QString pillText;
        QColor dotColor;
        const bool wide = (width() >= 480);
        switch (m_channelLabelMode) {
        case ChannelLabelNameOnly:
            pillText = wide ? QStringLiteral("通道: 仅名称") : QStringLiteral("仅名称");
            dotColor = QColor(0x34, 0xD3, 0x99);
            break;
        case ChannelLabelChOnly:
            pillText = wide ? QStringLiteral("通道: 仅CH") : QStringLiteral("仅CH");
            dotColor = QColor(0xFB, 0xBF, 0x24);
            break;
        case ChannelLabelBoth:
        default:
            pillText = wide ? QStringLiteral("通道: 名称+CH") : QStringLiteral("名称+CH");
            dotColor = QColor(0x38, 0xBD, 0xF8);
            break;
        }
        const int pillW = p.fontMetrics().horizontalAdvance(pillText) + 22;
        if (rightBadgeX - pillW >= leftX + 48) {
            m_labelModeRect = QRect(rightBadgeX - pillW, 5, pillW, 19);
            p.setPen(QPen(m_hoverLabelMode ? QColor(0x38, 0xBD, 0xF8) : QColor(0x2E, 0x5A, 0x7B), 1.0));
            p.setBrush(m_hoverLabelMode ? QColor(0x16, 0x32, 0x4B) : QColor(0x10, 0x20, 0x33));
            p.drawRoundedRect(m_labelModeRect, 4, 4);
            p.setPen(Qt::NoPen);
            p.setBrush(dotColor);
            p.drawEllipse(QPointF(m_labelModeRect.left() + 8.5, m_labelModeRect.center().y() + 0.5), 2.8, 2.8);
            p.setPen(m_hoverLabelMode ? QColor(0xF0, 0xFA, 0xFF) : QColor(0x9A, 0xD9, 0xF5));
            p.drawText(m_labelModeRect.adjusted(14, 0, -5, 0), Qt::AlignVCenter | Qt::AlignLeft, pillText);
            rightBadgeX -= (pillW + 6);
        }
    }

    if (m_model) {
        const auto &completed = m_model->completedCapture();
        const quint8 event = m_replayRecord ? m_replayRecord->triggerEvent
            : !m_recordReplay && completed.received && !m_model->capturePreview().received
                ? completed.triggerEvent : 0;
        if (event == FRAME_TRIGGER_EVENT_AUTO || event == FRAME_TRIGGER_EVENT_FORCED)
            drawTopPill(triggerEventText(event), QColor("#F6BF72"), QColor("#302519"), QColor("#735124"), false);
        if (m_rollActive && !m_recordReplay)
            drawTopPill(QStringLiteral("ROLL"), QColor("#34D399"), QColor("#102B22"), QColor("#216E52"), true);
        if (m_xyEnabled)
            drawTopPill(QStringLiteral("XY %1-%2").arg(formatAnalogChannelLabel(m_xyChX),
                                                       formatAnalogChannelLabel(m_xyChY)),
                        QColor("#E5F8FF"), QColor("#173B54"), QColor("#2C78A4"), true);
        if (m_zoomEnabled)
            drawTopPill(QStringLiteral("ZOOM ×%1").arg(m_zoomFactor, 0, 'f', 1),
                        QColor("#79DBFF"), QColor("#122638"), QColor("#255A7A"), true);
        if (!m_recordReplay) {
            switch (m_model->acqProcessMode()) {
            case AcqProcessMode::Average:
                drawTopPill(QStringLiteral("AVG ×%1").arg(m_model->averageCount()),
                            QColor("#B3E3F5"), QColor("#162B3E"), QColor("#2A5778"), true);
                break;
            case AcqProcessMode::HiRes:
                drawTopPill(QStringLiteral("Hi-Res"), QColor("#B3E3F5"), QColor("#162B3E"), QColor("#2A5778"), true);
                break;
            case AcqProcessMode::Envelope:
                drawTopPill(QStringLiteral("包络"), QColor("#FFD29A"), QColor("#302519"), QColor("#735124"), false);
                break;
            case AcqProcessMode::PeakDetect:
                drawTopPill(QStringLiteral("峰值检测"), QColor("#B3E3F5"), QColor("#162B3E"), QColor("#2A5778"), false);
                break;
            case AcqProcessMode::Sample:
                break;
            }
        }
    }

    // 左侧屏标题 + 采样率/深度摘要
    {
        QString title = m_recordReplay ? accessibleName()
            : QStringLiteral("屏 %1").arg(m_screenNumber);
        if (m_recordReplay && !m_replayRecord)
            title += QStringLiteral(" · 未载入记录");
        auto formatPtsCompact = [](quint64 pts) -> QString {
            if (pts >= 1000000000ULL) return QStringLiteral("%1G pts").arg(double(pts) / 1e9, 0, 'f', 2);
            if (pts >= 1000000ULL) return QStringLiteral("%1M pts").arg(double(pts) / 1e6, 0, 'f', pts >= 10000000ULL ? 1 : 2);
            if (pts >= 10000ULL) return QStringLiteral("%1K pts").arg(double(pts) / 1e3, 0, 'f', 1);
            return QStringLiteral("%1 pts").arg(QLocale().toString(pts));
        };
        QString meta;
        if (m_recordReplay && m_replayRecord) {
            if (m_recordSampleRate > 0)
                meta = ScopeDsp::formatSiValue(double(m_recordSampleRate), QStringLiteral("S/s"), 3);
            if (m_recordPoints > 0)
                meta += QStringLiteral(" · %1").arg(formatPtsCompact(m_recordPoints));
        } else if (m_model) {
            double rate = 0.0;
            quint64 pts = 0;
            const auto &cap = m_model->capturePreview().received ? m_model->capturePreview() : m_model->completedCapture();
            if (cap.received && cap.sampleRate > 0) {
                rate = double(cap.sampleRate);
                pts = quint64(cap.points);
            } else if (m_focusChannel >= 0 && m_focusChannel < m_model->numChannels()) {
                rate = m_model->channelInfo(m_focusChannel).sampleRate;
            }
            if (rate > 0.0)
                meta = ScopeDsp::formatSiValue(rate, QStringLiteral("S/s"), 3);
            if (pts > 0)
                meta += QStringLiteral(" · %1").arg(formatPtsCompact(pts));
        }

        const int availLeftW = qMax(40, rightBadgeX - leftX - 4);
        p.setFont(uiFont);
        const QString fullTitle = meta.isEmpty() ? title : QStringLiteral("%1  %2").arg(title, meta);
        const QString elided = p.fontMetrics().elidedText(fullTitle, Qt::ElideRight, availLeftW);
        p.setPen(m_active ? QColor(0xE2, 0xEE, 0xFA) : QColor(0x88, 0x9C, 0xB3));
        p.drawText(QRect(leftX, 4, availLeftW, 20), Qt::AlignLeft | Qt::AlignVCenter, elided);
    }
    uiFont.setBold(false);
    p.setFont(uiFont);

    const QRect mainPr = mainPlotRect();
    const QRect ovPr = overviewRect();
    if (mainPr.width() <= 10 || mainPr.height() <= 10) return;

    m_t0HitRect = QRect();
    m_baselineHits.clear();
    m_badgeHits.clear();
    m_badgeOverflowRect = {};
    m_badgeOverflowText.clear();
    m_serialHits.clear();
    m_spiHits.clear();
    m_busHits.clear();

    if (m_xyEnabled) {
        p.save();
        p.setClipRect(mainPr);
        drawXyPlot(p, mainPr);
        drawCursors(p, mainPr);
        p.restore();
        drawChannelBadges(p);
        return;
    }

    const bool useTraceCache = !m_xyEnabled && m_persistenceMs == 0;

    // Overview strip when Zoom enabled（实时/静止/回放态统一使用 m_overviewCache，数据到达时由 invalidateTraceCache 自动失效）
    if (ovPr.isValid()) {
        p.save();
        p.setClipRect(ovPr);
        if (useTraceCache) {
            const qreal dpr = devicePixelRatioF();
            const QSize targetSize(qMax(1, qRound(ovPr.width() * dpr)),
                                   qMax(1, qRound(ovPr.height() * dpr)));
            if (!m_overviewCacheValid || m_overviewCacheSize != ovPr.size() ||
                !qFuzzyCompare(1.0 + m_overviewCacheDpr, 1.0 + dpr) || m_overviewCache.isNull()) {
                if (m_overviewCache.size() != targetSize)
                    m_overviewCache = QPixmap(targetSize);
                m_overviewCache.setDevicePixelRatio(dpr);
                m_overviewCache.fill(QColor(0x0B, 0x11, 0x1B));

                QPainter op(&m_overviewCache);
                op.translate(-ovPr.topLeft());
                op.setClipRect(ovPr);
                op.setRenderHint(QPainter::Antialiasing, false);
                op.setPen(QColor("#29384B"));
                op.drawRect(ovPr.adjusted(0, 0, -1, -1));
                if (m_model) {
                    const int nch = qMin(m_model->numChannels(), 32);
                    for (int ch = 0; ch < nch; ++ch) {
                        if (!(m_channelMask & (1u << ch))) continue;
                        if (!m_recordReplay && !m_model->channelInfo(ch).enabled) continue;
                        drawChannel(op, ovPr, ch, true);
                    }
                }
                if (m_showTriggerMarkers) drawTimeReference(op, ovPr, false);
                m_overviewCacheSize = ovPr.size();
                m_overviewCacheDpr = dpr;
                m_overviewCacheValid = true;
            }
            p.drawPixmap(ovPr.topLeft(), m_overviewCache);
        } else {
            p.fillRect(ovPr, QColor(0x0B, 0x11, 0x1B));
            p.setPen(QColor("#29384B"));
            p.drawRect(ovPr.adjusted(0, 0, -1, -1));
            if (m_model) {
                const int nch = qMin(m_model->numChannels(), 32);
                for (int ch = 0; ch < nch; ++ch) {
                    if (!(m_channelMask & (1u << ch))) continue;
                    if (!m_recordReplay && !m_model->channelInfo(ch).enabled) continue;
                    drawChannel(p, ovPr, ch, true);
                }
            }
            if (m_showTriggerMarkers) drawTimeReference(p, ovPr, false);
        }
        const double wRatio = 1.0 / qMax(1.0, m_zoomFactor);
        const double leftR = qBound(0.0, m_zoomCenterRatio - wRatio * 0.5, 1.0 - wRatio);
        const QRect zoomWindow(ovPr.left() + qRound(leftR * ovPr.width()), ovPr.top() + 1,
                               qMax(8, qRound(wRatio * ovPr.width())), ovPr.height() - 2);
        p.setPen(QPen(QColor("#54C6EF"), 1));
        p.setBrush(QColor(0x54, 0xC6, 0xEF, 38));
        p.drawRect(zoomWindow);
        p.restore();
    }

    // 主绘图区（实时/静止/回放态缓存网格与通道波形，光标拖动/悬停/选区零重构；1x DPI 直写扫描线零 QStroker/零重画网格）
    p.save();
    p.setClipRect(mainPr);
    if (useTraceCache) {
        const qreal dpr = devicePixelRatioF();
        const bool isDpr1 = qFuzzyCompare(1.0 + dpr, 1.0 + 1.0);
        if (isDpr1) {
            if (!m_traceCacheValid || m_traceCacheSize != mainPr.size() ||
                !qFuzzyCompare(1.0 + m_traceCacheDpr, 1.0 + dpr) || m_traceImage.isNull()) {
                if (m_gridImageSize != mainPr.size() || m_gridImage.isNull()) {
                    m_gridImage = QImage(mainPr.size(), QImage::Format_RGB32);
                    m_gridImage.fill(QColor(0x08, 0x0C, 0x14).rgb());
                    QPainter gp(&m_gridImage);
                    gp.translate(-mainPr.topLeft());
                    gp.setClipRect(mainPr);
                    gp.setRenderHint(QPainter::Antialiasing, false);
                    drawGrid(gp, mainPr);
                    m_gridImageSize = mainPr.size();
                }
                if (m_traceImage.size() != mainPr.size() || m_traceImage.format() != QImage::Format_RGB32)
                    m_traceImage = QImage(mainPr.size(), QImage::Format_RGB32);
                std::memcpy(m_traceImage.bits(), m_gridImage.constBits(),
                            size_t(m_gridImage.bytesPerLine()) * size_t(m_gridImage.height()));

                m_directRasterBits = m_traceImage.bits();
                m_directRasterBpl = m_traceImage.bytesPerLine();
                m_directRasterW = m_traceImage.width();
                m_directRasterH = m_traceImage.height();
                m_directRasterOrigin = mainPr.topLeft();

                QPainter cp(&m_traceImage);
                cp.translate(-mainPr.topLeft());
                cp.setClipRect(mainPr);
                cp.setRenderHint(QPainter::Antialiasing, false);
                if (m_model) {
                    const int nch = qMin(m_model->numChannels(), 32);
                    const quint32 mask = m_channelMask;
                    for (int ch = 0; ch < nch; ++ch) {
                        if (!(mask & (1u << ch))) continue;
                        if (!m_recordReplay && !m_model->channelInfo(ch).enabled) continue;
                        drawChannel(cp, mainPr, ch, false);
                    }
                    drawMathAndRefs(cp, mainPr, false);
                }
                m_directRasterBits = nullptr;
                m_traceCacheSize = mainPr.size();
                m_traceCacheDpr = dpr;
                m_traceCacheValid = true;
            }
            p.drawImage(mainPr.topLeft(), m_traceImage);
        } else {
            const QSize targetSize(qMax(1, qRound(mainPr.width() * dpr)),
                                   qMax(1, qRound(mainPr.height() * dpr)));
            if (!m_traceCacheValid || m_traceCacheSize != mainPr.size() ||
                !qFuzzyCompare(1.0 + m_traceCacheDpr, 1.0 + dpr) || m_traceCache.isNull()) {
                if (m_traceCache.size() != targetSize)
                    m_traceCache = QPixmap(targetSize);
                m_traceCache.setDevicePixelRatio(dpr);
                m_traceCache.fill(QColor(0x08, 0x0C, 0x14));

                QPainter cp(&m_traceCache);
                cp.translate(-mainPr.topLeft());
                cp.setClipRect(mainPr);
                cp.setRenderHint(QPainter::Antialiasing, false);
                drawGrid(cp, mainPr);
                if (m_model) {
                    const int nch = qMin(m_model->numChannels(), 32);
                    const quint32 mask = m_channelMask;
                    for (int ch = 0; ch < nch; ++ch) {
                        if (!(mask & (1u << ch))) continue;
                        if (!m_recordReplay && !m_model->channelInfo(ch).enabled) continue;
                        drawChannel(cp, mainPr, ch, false);
                    }
                    drawMathAndRefs(cp, mainPr, false);
                }
                m_traceCacheSize = mainPr.size();
                m_traceCacheDpr = dpr;
                m_traceCacheValid = true;
            }
            p.drawPixmap(mainPr.topLeft(), m_traceCache);
        }
    } else {
        drawGrid(p, mainPr);

        if (m_persistenceMs != 0 && !m_persistenceImage.isNull() &&
            m_persistenceLogicalSize == mainPr.size()) {
            p.drawImage(mainPr.topLeft(), m_persistenceImage);
        }

        if (m_model) {
            const int nch = qMin(m_model->numChannels(), 32);
            for (int ch = 0; ch < nch; ++ch) {
                if (!(m_channelMask & (1u << ch))) continue;
                if (!m_recordReplay && !m_model->channelInfo(ch).enabled) continue;
                drawChannel(p, mainPr, ch, false);
            }
            drawMathAndRefs(p, mainPr, false);
        }
    }

    if (m_recordReplay ? m_recordHasTriggerLevel : m_showTriggerMarkers && m_showTriggerLevel) {
        const double y = trigLevelToY(m_trigLevelV);
        if (y >= mainPr.top() && y <= mainPr.bottom()) {
            const QColor lineColor("#F2AA62");
            p.setPen(QPen(lineColor, 1, Qt::DashLine));
            p.drawLine(QPointF(mainPr.left(), y), QPointF(mainPr.right(), y));
            QFont font = p.font();
            font.setPointSize(8);
            p.setFont(font);
            const QString trigUnit = (m_model && m_model->trigSource() >= 0 && m_model->trigSource() < m_model->numChannels())
                ? m_model->channel(m_model->trigSource()).unit : QStringLiteral("V");
            const QString label = QStringLiteral("T %1 %2").arg(m_trigLevelV, 0, 'f', 3).arg(trigUnit);
            const int tw = p.fontMetrics().horizontalAdvance(label) + 12;
            const int th = p.fontMetrics().height() + 5;
            const QRect marker(mainPr.right() - tw - 4, qRound(y) - th / 2, tw, th);
            p.setPen(lineColor);
            p.setBrush(QColor("#302519"));
            p.drawRoundedRect(marker, 3, 3);
            p.drawText(marker, Qt::AlignCenter, label);
        }
    }

    if (m_showTriggerMarkers) drawTimeReference(p, mainPr, true);
    drawMaskOverlay(p, mainPr);
    drawMeasurementCallout(p, mainPr);
    drawCursors(p, mainPr);
    if (isGenericBusKind(m_activeDecodeBus))
        drawBusDecodeOverlay(p, mainPr);
    else if (m_activeDecodeBus == ProtocolBusKind::Spi)
        drawSpiDecodeOverlay(p, mainPr);
    else
        drawSerialDecodeOverlay(p, mainPr);
    drawEmptyStateOverlay(p, mainPr);
    p.restore();

    drawBaselineMarkers(p, mainPr);
    drawAxisLabels(p, mainPr);
    drawChannelBadges(p);

    if (m_selectingZoom) {
        const QRect selection = QRect(m_zoomStartPos, m_zoomCurrentPos).normalized().intersected(mainPr);
        if (selection.isValid()) {
            p.setPen(QPen(QColor(0xFF, 0xE4, 0x00), 1, Qt::DashLine));
            p.setBrush(QColor(0xFF, 0xE4, 0x00, 28));
            p.drawRect(selection);
        }
    }
}

void WaveformWidget::stampPersistence(const QRect &r)
{
    if (!m_model || m_persistenceMs == 0 || m_xyEnabled || r.width() <= 10 || r.height() <= 10)
        return;

    const quint64 seq = m_model->totalPushed() ^ (quint64(m_model->completedCapture().received) << 32);
    const qreal dpr = devicePixelRatioF();
    const QSize physSize(qMax(1, qRound(r.width() * dpr)), qMax(1, qRound(r.height() * dpr)));
    if (m_persistenceImage.size() != physSize || m_persistenceLogicalSize != r.size() ||
        !qFuzzyCompare(1.0 + m_persistenceDpr, 1.0 + dpr)) {
        m_persistenceImage = QImage(physSize, QImage::Format_ARGB32_Premultiplied);
        m_persistenceImage.setDevicePixelRatio(dpr);
        m_persistenceImage.fill(Qt::transparent);
        m_persistenceLogicalSize = r.size();
        m_persistenceDpr = dpr;
        m_persistenceFadeTimer.restart();
    } else if (m_persistenceMs > 0) {
        const qint64 dt = m_persistenceFadeTimer.isValid() ? m_persistenceFadeTimer.restart() : 30;
        const int alpha = qBound(180, int(std::round(255.0 * std::exp(-double(qMax<qint64>(1, dt)) / double(m_persistenceMs)))), 252);
        QPainter fader(&m_persistenceImage);
        fader.setCompositionMode(QPainter::CompositionMode_DestinationIn);
        fader.fillRect(QRect(QPoint(0, 0), r.size()), QColor(255, 255, 255, alpha));
    }

    if (seq == m_lastPersistedSeq && m_lastPersistedSeq != 0) return;
    m_lastPersistedSeq = seq;

    QPainter stamp(&m_persistenceImage);
    stamp.translate(-r.topLeft());
    stamp.setClipRect(r);
    const int nch = qMin(m_model->numChannels(), 32);
    for (int ch = 0; ch < nch; ++ch) {
        if (!(m_channelMask & (1u << ch))) continue;
        if (!m_recordReplay && !m_model->channelInfo(ch).enabled) continue;
        drawChannel(stamp, r, ch, false);
    }
}

void WaveformWidget::invalidateTraceCache()
{
    m_traceCacheValid = false;
    m_overviewCacheValid = false;
    m_xyCacheKey.valid = false;
}

void WaveformWidget::resetPixelColumnBuffer(int width) const
{
    if (width <= 0) {
        m_colLines.clear();
        return;
    }
    if (m_colMinY.size() < width) m_colMinY.resize(width);
    if (m_colMaxY.size() < width) m_colMaxY.resize(width);
    if (m_colHas.size() < width) m_colHas.resize(width);
    std::memset(m_colHas.data(), 0, size_t(width));
    m_colLines.clear();
}

void WaveformWidget::appendPixelColumnSample(int col, int yTop, int yBot, int width,
                                             bool &hasLeft, int &leftCol, int &leftTop, int &leftBot,
                                             bool &hasRight, int &rightCol, int &rightTop, int &rightBot) const
{
    if (col < 0) {
        if (!hasLeft || col > leftCol) {
            hasLeft = true;
            leftCol = col;
            leftTop = yTop;
            leftBot = yBot;
        } else if (col == leftCol) {
            if (yTop < leftTop) leftTop = yTop;
            if (yBot > leftBot) leftBot = yBot;
        }
        return;
    }
    if (col >= width) {
        if (!hasRight || col < rightCol) {
            hasRight = true;
            rightCol = col;
            rightTop = yTop;
            rightBot = yBot;
        } else if (col == rightCol) {
            if (yTop < rightTop) rightTop = yTop;
            if (yBot > rightBot) rightBot = yBot;
        }
        return;
    }
    if (!m_colHas[col]) {
        m_colHas[col] = 1;
        m_colMinY[col] = yTop;
        m_colMaxY[col] = yBot;
    } else {
        if (yTop < m_colMinY[col]) m_colMinY[col] = yTop;
        if (yBot > m_colMaxY[col]) m_colMaxY[col] = yBot;
    }
}

void WaveformWidget::flushPixelColumns(QPainter &p, const QRect &pr,
                                       bool hasLeft, int leftCol, int leftTop, int leftBot,
                                       bool hasRight, int rightCol, int rightTop, int rightBot) const
{
    const int w = pr.width();
    if (w <= 0) return;

    // 1x DPI 直接光栅化快路径：支持 DPO 数字荧光密度灰度（热核高亮 + 噪声边缘柔化余晖）
    if (m_directRasterBits != nullptr) {
        uchar *const bits = m_directRasterBits;
        const int bpl = m_directRasterBpl;
        const int imgW = m_directRasterW;
        const int imgH = m_directRasterH;
        const int ox = m_directRasterOrigin.x();
        const int oy = m_directRasterOrigin.y();
        const QColor baseCol = p.pen().color();
        const int cr = baseCol.red();
        const int cg = baseCol.green();
        const int cb = baseCol.blue();
        const QRgb solidRgb = baseCol.rgb();
        const int baseX = pr.left() - ox;
        const bool dpo = m_phosphorGrading;

        auto blendPixel = [&](int ix, int iy, int alpha, int whiteBoost) {
            if (static_cast<unsigned>(ix) >= static_cast<unsigned>(imgW) ||
                static_cast<unsigned>(iy) >= static_cast<unsigned>(imgH) || alpha <= 0) {
                return;
            }
            QRgb *dstPtr = reinterpret_cast<QRgb *>(bits + size_t(iy) * size_t(bpl) + size_t(ix) * 4u);
            if (!dpo || (alpha >= 254 && whiteBoost <= 0)) {
                *dstPtr = solidRgb;
                return;
            }
            const int sr = qMin(255, cr + ((255 - cr) * whiteBoost >> 8));
            const int sg = qMin(255, cg + ((255 - cg) * whiteBoost >> 8));
            const int sb = qMin(255, cb + ((255 - cb) * whiteBoost >> 8));
            const QRgb bg = *dstPtr;
            const int invA = 256 - qMin(256, alpha);
            // Screen-biased phosphor blend so overlapping traces and graticule glow naturally
            const int nr = qMin(255, ((qRed(bg) * invA) >> 8) + ((sr * alpha) >> 8));
            const int ng = qMin(255, ((qGreen(bg) * invA) >> 8) + ((sg * alpha) >> 8));
            const int nb = qMin(255, ((qBlue(bg) * invA) >> 8) + ((sb * alpha) >> 8));
            *dstPtr = qRgb(nr, ng, nb);
        };

        auto drawVSpan = [&](int ix, int iy0, int iy1) {
            if (ix < 0 || ix >= imgW) return;
            if (iy0 > iy1) std::swap(iy0, iy1);
            if (iy1 < 0 || iy0 >= imgH) return;
            if (!dpo) {
                const int c0 = qMax(0, iy0);
                const int c1 = qMin(imgH - 1, iy1);
                uchar *row = bits + size_t(c0) * size_t(bpl) + size_t(ix) * 4u;
                for (int y = c0; y <= c1; ++y, row += bpl)
                    *reinterpret_cast<QRgb *>(row) = solidRgb;
                return;
            }
            const int span = iy1 - iy0;
            if (span == 0) {
                blendPixel(ix, iy0 - 1, 58, 0);
                blendPixel(ix, iy0,     246, 56);
                blendPixel(ix, iy0 + 1, 58, 0);
                return;
            }
            if (span <= 2) {
                blendPixel(ix, iy0 - 1, 44, 0);
                for (int y = iy0; y <= iy1; ++y)
                    blendPixel(ix, y, 228, 44);
                blendPixel(ix, iy1 + 1, 44, 0);
                return;
            }
            // DPO Intensity Grading across multi-sample column envelope:
            // High hit-density incandescent core near center, translucent phosphor halo toward noise/glitch extremes
            const double mid = 0.5 * double(iy0 + iy1);
            const double invHalf = 1.0 / qMax(1.0, 0.5 * double(span));
            const int c0 = qMax(0, iy0);
            const int c1 = qMin(imgH - 1, iy1);
            blendPixel(ix, iy0 - 1, 34, 0);
            for (int y = c0; y <= c1; ++y) {
                const double d = qMin(1.0, std::fabs(double(y) - mid) * invHalf);
                // Smooth bell-shaped phosphor hit-density curve: (1 - d^2)
                const double dens = 1.0 - d * d * 0.78;
                const int alpha = qBound(56, int(62.0 + 184.0 * dens), 248);
                const int hotCore = (d < 0.36) ? int((0.36 - d) * 195.0) : 0;
                blendPixel(ix, y, alpha, hotCore);
            }
            blendPixel(ix, iy1 + 1, 34, 0);
        };

        auto drawSeg = [&](int x0, int y0, int x1, int y1) {
            const int ix0 = x0 - ox, iy0 = y0 - oy;
            const int ix1 = x1 - ox, iy1 = y1 - oy;
            if (ix0 == ix1) {
                drawVSpan(ix0, iy0, iy1);
                return;
            }
            if (ix1 == ix0 + 1) {
                const int iyMid = (iy0 + iy1) >> 1;
                drawVSpan(ix0, iy0, iyMid);
                drawVSpan(ix1, iyMid, iy1);
                return;
            }
            int dx = std::abs(ix1 - ix0);
            int dy = -std::abs(iy1 - iy0);
            const int sx = (ix0 < ix1) ? 1 : -1;
            const int sy = (iy0 < iy1) ? 1 : -1;
            int err = dx + dy;
            int cx = ix0, cy = iy0;
            for (;;) {
                if (dpo) {
                    blendPixel(cx, cy - 1, 46, 0);
                    blendPixel(cx, cy,     236, 48);
                    blendPixel(cx, cy + 1, 46, 0);
                } else if (static_cast<unsigned>(cx) < static_cast<unsigned>(imgW) &&
                           static_cast<unsigned>(cy) < static_cast<unsigned>(imgH)) {
                    *reinterpret_cast<QRgb *>(bits + size_t(cy) * size_t(bpl) + size_t(cx) * 4u) = solidRgb;
                }
                if (cx == ix1 && cy == iy1) break;
                const int e2 = err << 1;
                if (e2 >= dy) { err += dy; cx += sx; }
                if (e2 <= dx) { err += dx; cy += sy; }
            }
        };

        auto connectColsDirect = [&](int cPrev, int pTop, int pBot, int cCur, int cTop, int cBot) {
            const int xPrev = pr.left() + cPrev;
            const int xCur = pr.left() + cCur;
            if (cTop > pBot + 1) {
                drawSeg(xPrev, pBot, xCur, cTop);
            } else if (cBot < pTop - 1) {
                drawSeg(xPrev, pTop, xCur, cBot);
            } else if ((cTop == cBot && pTop == pBot) || cCur > cPrev + 1) {
                const int yA = qBound(pTop, cTop, pBot);
                const int yB = qBound(cTop, yA, cBot);
                drawSeg(xPrev, yA, xCur, yB);
            }
        };

        const quint8 *const hasPtr = m_colHas.constData();
        const int *const minPtr = m_colMinY.constData();
        const int *const maxPtr = m_colMaxY.constData();
        bool hasPrev = hasLeft;
        int prevCol = leftCol;
        int prevTop = leftTop;
        int prevBot = leftBot;

        for (int col = 0; col < w; ++col) {
            if (!hasPtr[col]) continue;
            const int yTop = minPtr[col];
            const int yBot = maxPtr[col];
            if (hasPrev) {
                connectColsDirect(prevCol, prevTop, prevBot, col, yTop, yBot);
                if (yTop < yBot || prevTop != prevBot)
                    drawVSpan(baseX + col, yTop - oy, yBot - oy);
            } else {
                drawVSpan(baseX + col, yTop - oy, yBot - oy);
            }
            hasPrev = true;
            prevCol = col;
            prevTop = yTop;
            prevBot = yBot;
        }
        if (hasRight && hasPrev)
            connectColsDirect(prevCol, prevTop, prevBot, rightCol, rightTop, rightBot);
        return;
    }

    m_colLines.reserve(w * 2);

    bool hasPrev = hasLeft;
    int prevCol = leftCol;
    int prevTop = leftTop;
    int prevBot = leftBot;

    auto connectCols = [&](int cPrev, int pTop, int pBot, int cCur, int cTop, int cBot) {
        const int xPrev = pr.left() + cPrev;
        const int xCur = pr.left() + cCur;
        if (cTop > pBot + 1) {
            m_colLines.append(QLine(xPrev, pBot, xCur, cTop));
        } else if (cBot < pTop - 1) {
            m_colLines.append(QLine(xPrev, pTop, xCur, cBot));
        } else if ((cTop == cBot && pTop == pBot) || cCur > cPrev + 1) {
            const int yA = qBound(pTop, cTop, pBot);
            const int yB = qBound(cTop, yA, cBot);
            m_colLines.append(QLine(xPrev, yA, xCur, yB));
        }
    };

    for (int col = 0; col < w; ++col) {
        if (!m_colHas[col]) continue;
        const int yTop = m_colMinY[col];
        const int yBot = m_colMaxY[col];
        const int x = pr.left() + col;
        if (hasPrev) {
            connectCols(prevCol, prevTop, prevBot, col, yTop, yBot);
            if (yTop < yBot || prevTop != prevBot)
                m_colLines.append(QLine(x, yTop, x, yBot));
        } else {
            m_colLines.append(QLine(x, yTop, x, yBot));
        }
        hasPrev = true;
        prevCol = col;
        prevTop = yTop;
        prevBot = yBot;
    }

    if (hasRight && hasPrev)
        connectCols(prevCol, prevTop, prevBot, rightCol, rightTop, rightBot);

    if (!m_colLines.isEmpty())
        p.drawLines(m_colLines);
}

void WaveformWidget::drawGrid(QPainter &p, const QRect &r)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);

    // Deep obsidian CRT/OLED canvas with subtle vertical vignette depth
    QLinearGradient bgGrad(r.topLeft(), r.bottomLeft());
    bgGrad.setColorAt(0.0, QColor(0x03, 0x06, 0x0B));
    bgGrad.setColorAt(0.5, QColor(0x05, 0x09, 0x11));
    bgGrad.setColorAt(1.0, QColor(0x03, 0x06, 0x0B));
    p.fillRect(r, bgGrad);

    // Minor 10x8 graticule lines (fine precision dotted divisions)
    QPen minorPen(QColor(0x17, 0x26, 0x38), 0, Qt::DotLine);
    p.setPen(minorPen);
    for (int i = 1; i < 10; ++i) {
        if (i == 5) continue;
        const int x = r.left() + i * r.width() / 10;
        p.drawLine(x, r.top(), x, r.bottom());
    }
    for (int i = 1; i < 8; ++i) {
        if (i == 4) continue;
        const int y = r.top() + i * r.height() / 8;
        p.drawLine(r.left(), y, r.right(), y);
    }

    // Center X / Y optical crosshair reticles + 5-subdivision tick marks (0.2 div precision reticle)
    const int cx = r.left() + r.width() / 2;
    const int cy = r.top() + r.height() / 2;
    p.setPen(QPen(QColor(0x28, 0x3F, 0x5A), 0));
    p.drawLine(r.left(), cy, r.right(), cy);
    p.drawLine(cx, r.top(), cx, r.bottom());

    p.setPen(QPen(QColor(0x37, 0x54, 0x75), 0));
    for (int sub = 1; sub < 50; ++sub) {
        if (sub % 5 == 0) continue;
        const int tx = r.left() + int(std::round(double(sub) * double(r.width()) / 50.0));
        p.drawLine(tx, cy - 2, tx, cy + 2);
    }
    for (int sub = 1; sub < 40; ++sub) {
        if (sub % 5 == 0) continue;
        const int ty = r.top() + int(std::round(double(sub) * double(r.height()) / 40.0));
        p.drawLine(cx - 2, ty, cx + 2, ty);
    }
    // Major division ticks on center axes
    p.setPen(QPen(QColor(0x46, 0x68, 0x8F), 0));
    for (int i = 1; i < 10; ++i) {
        const int tx = r.left() + i * r.width() / 10;
        p.drawLine(tx, cy - 4, tx, cy + 4);
    }
    for (int i = 1; i < 8; ++i) {
        const int ty = r.top() + i * r.height() / 8;
        p.drawLine(cx - 4, ty, cx + 4, ty);
    }

    // Crisp outer instrument graticule bezel
    p.setPen(QPen(QColor(0x23, 0x36, 0x4D), 0));
    p.setBrush(Qt::NoBrush);
    p.drawRect(r.adjusted(0, 0, -1, -1));
    p.restore();
}

bool WaveformWidget::analogTraceVisible(int ch) const
{
    return ch < 32 && (m_channelMask & (1u << ch)) &&
        (m_recordReplay || m_model->channelInfo(ch).enabled);
}

bool WaveformWidget::mathTraceVisible() const
{
    return !m_xyEnabled && !m_recordReplay && m_model->mathConfig().enabled;
}

bool WaveformWidget::referenceTraceVisible(int slot) const
{
    const auto &ref = m_model->refWaveform(slot);
    return mathTraceVisible() && ref.valid && ref.visible;
}

bool WaveformWidget::serialDiffVisible() const
{
    return m_activeDecodeBus == ProtocolBusKind::Serial &&
        !m_xyEnabled && !m_recordReplay && m_serialCfg.enabled && m_serialCfg.differential &&
        m_serialCfg.showDiffTrace && m_serialCfg.chA >= 0 && m_serialCfg.chB >= 0 &&
        m_serialCfg.chA < m_model->numChannels() && m_serialCfg.chB < m_model->numChannels() &&
        m_serialCfg.chA != m_serialCfg.chB;
}

void WaveformWidget::drawBaselineMarkers(QPainter &p, const QRect &r)
{
    if (!m_model || !m_perChannelVertical) return;
    QFont f = p.font();
    f.setPointSize(7);
    f.setBold(true);
    p.setFont(f);

    auto drawOneMarker = [&](int ch, const QString &tag, const QColor &col) {
        const int rawY = qRound(voltageToYForChannel(ch, 0.0, r));
        const bool clampedTop = rawY < r.top();
        const bool clampedBot = rawY > r.bottom();
        const int cy = qBound(r.top() + 7, rawY, r.bottom() - 7);
        const QRect box(2, cy - 7, 22, 14);
        m_baselineHits.append({ch, box.adjusted(-2, -3, 6, 3)});

        p.setPen(ch == m_focusChannel ? QColor("#FFFFFF") : col);
        p.setBrush(col.darker(ch == m_focusChannel ? 140 : 210));
        QPolygon poly;
        if (clampedTop) {
            poly << QPoint(2, cy + 5) << QPoint(12, cy - 6) << QPoint(22, cy + 5);
        } else if (clampedBot) {
            poly << QPoint(2, cy - 5) << QPoint(12, cy + 6) << QPoint(22, cy - 5);
        } else {
            poly << QPoint(2, cy - 6) << QPoint(17, cy - 6) << QPoint(23, cy)
                 << QPoint(17, cy + 6) << QPoint(2, cy + 6);
        }
        p.drawPolygon(poly);
        p.setPen(QColor("#080C14"));
        p.drawText(box.adjusted(0, 0, -2, 0), Qt::AlignCenter, tag);
    };

    auto drawAnalogMarker = [&](int ch) {
        if (analogTraceVisible(ch))
            drawOneMarker(ch, QString::number(ch), m_model->channelInfo(ch).color);
    };
    for (int ch = 0; ch < m_model->numChannels(); ++ch)
        if (ch != m_focusChannel) drawAnalogMarker(ch);
    if (mathTraceVisible())
        drawOneMarker(WaveformModel::kMathChannelIndex, QStringLiteral("M1"), m_model->mathConfig().color);
    for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
        if (!referenceTraceVisible(slot)) continue;
        const auto &ref = m_model->refWaveform(slot);
        drawOneMarker(WaveformModel::kMathChannelIndex + 1 + slot,
                      QStringLiteral("R%1").arg(slot + 1), ref.color);
    }
    if (m_focusChannel >= 0 && m_focusChannel < m_model->numChannels())
        drawAnalogMarker(m_focusChannel);
}

int WaveformWidget::baselineChannelAt(const QPoint &pos) const
{
    // Markers may overlap at zero. Hit-test the one drawn on top first.
    if (m_perChannelVertical) {
        for (auto hit = m_baselineHits.crbegin(); hit != m_baselineHits.crend(); ++hit)
            if (hit->ch <= WaveformModel::kMathChannelIndex && hit->rect.contains(pos)) return hit->ch;
    }
    return -1;
}

bool WaveformWidget::hasIndependentVerticalPosition(int ch) const
{
    return m_perChannelVertical && m_model &&
        ((ch >= 0 && ch < m_model->numChannels()) ||
         (ch == WaveformModel::kMathChannelIndex && m_model->mathConfig().enabled));
}

void WaveformWidget::setTraceVerticalOffset(int ch, double offset)
{
    if (ch == WaveformModel::kMathChannelIndex) {
        auto cfg = m_model->mathConfig();
        const double clamped = qBound(-1000000.0, offset, 1000000.0);
        if (qAbs(cfg.offsetVal - clamped) <= 1e-9) return;
        cfg.offsetVal = clamped;
        m_model->setMathConfig(cfg);
    } else {
        m_model->setChannelDisplayOffset(ch, offset);
    }
}

bool WaveformWidget::canShowAbsoluteTime() const
{
    return m_recordReplay && m_replayRecord && m_replayRecord->hasAbsoluteTime();
}

void WaveformWidget::setAbsoluteTimeMode(bool enabled)
{
    m_absoluteTimeMode = enabled && canShowAbsoluteTime();
    update();
}

qint64 WaveformWidget::recordUtcAtMs(double timeMs) const
{
    const auto &info = m_replayRecord->info;
    return m_replayRecord->samplePosToUtcEpochNs((info.finite ? double(info.triggerPoint) : 0.0)
                                                 + timeMs * m_recordSampleRate / 1000.0);
}

void WaveformWidget::drawAxisLabels(QPainter &p, const QRect &r)
{
    QFont font = p.font();
    font.setFamily(QStringLiteral("Consolas"));
    font.setPixelSize(11);
    font.setBold(false);
    p.setFont(font);

    drawVerticalAxisLabels(p, r);

    p.setPen(QColor(0xB2, 0xC4, 0xD8));
    double endMs = 0.0, spanMs = 0.0;
    effectiveWindowBounds(endMs, spanMs, false);
    const double divMs = spanMs / 10.0;
    QString labels[11];
    const QFontMetrics metrics = p.fontMetrics();
    int widest = 0;
    for (int division = 0; division <= 10; ++division) {
        const double timeMs = endMs - (10 - division) * divMs;
        const double magnitude = qAbs(timeMs);
        auto &label = labels[division];
        if (m_absoluteTimeMode && canShowAbsoluteTime()) {
            label = formatDisplayEpochNsClock(recordUtcAtMs(timeMs), divMs >= 100 ? 3 : divMs >= 0.1 ? 6 : 9);
        } else if (magnitude < qMax(1e-12, divMs * 1e-6)) label = QStringLiteral("0");
        else if (magnitude < 0.001) label = QStringLiteral("%1 ns").arg(formatSignedAxisNumber(timeMs * 1e6, 5));
        else if (magnitude < 1.0) label = QStringLiteral("%1 µs").arg(formatSignedAxisNumber(timeMs * 1000.0, 5));
        else if (magnitude < 1000.0) label = QStringLiteral("%1 ms").arg(formatSignedAxisNumber(timeMs, 5));
        else label = QStringLiteral("%1 s").arg(formatSignedAxisNumber(timeMs / 1000.0, 5));
        widest = qMax(widest, metrics.horizontalAdvance(label));
    }
    if (m_absoluteTimeMode && canShowAbsoluteTime()) {
        const qint64 endUtcNs = recordUtcAtMs(endMs);
        p.drawText(r.adjusted(4, 2, -4, 0), Qt::AlignRight | Qt::AlignTop,
                   displayTimeZoneShortLabel(endUtcNs) + QLatin1Char(' ') +
                       formatDisplayEpochNsIso(endUtcNs).left(10));
    }
    int step = 1;
    for (int candidate : {1, 2, 5, 10}) {
        step = candidate;
        if (candidate * r.width() >= 10 * (widest + 10)) break;
    }
    int previousRight = -10;
    for (int division = 0; division <= 10; division += step) {
        const int x = r.left() + division * (r.width() - 1) / 10;
        const auto &label = labels[division];
        const int lw = metrics.horizontalAdvance(label) + 4;
        const int left = qBound(2, x - lw / 2, width() - lw - 2);
        if (left < previousRight + 4) continue;
        previousRight = left + lw;
        p.drawText(QRect(left, r.bottom() + 2, lw, 16), Qt::AlignHCenter | Qt::AlignTop, label);
    }
}

void WaveformWidget::drawVerticalAxisLabels(QPainter &p, const QRect &r) const
{
    int axisSource = -1;
    QColor labelColor(0xB8, 0xCA, 0xDE);
    if (m_perChannelVertical) {
        if (!m_model || serialDiffVisible()) return;
        auto isVisibleSource = [&](int src) -> bool {
            if (src >= 0 && src < m_model->numChannels()) return analogTraceVisible(src);
            if (src == WaveformModel::kMathChannelIndex) return mathTraceVisible();
            const int slot = src - (WaveformModel::kMathChannelIndex + 1);
            if (slot >= 0 && slot < WaveformModel::kRefCount) return referenceTraceVisible(slot);
            return false;
        };
        if (isVisibleSource(m_focusChannel)) {
            axisSource = m_focusChannel;
        } else {
            for (int ch = 0; ch < m_model->numChannels(); ++ch) {
                if (analogTraceVisible(ch)) { axisSource = ch; break; }
            }
            if (axisSource < 0 && mathTraceVisible())
                axisSource = WaveformModel::kMathChannelIndex;
            if (axisSource < 0) {
                for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
                    if (referenceTraceVisible(slot)) {
                        axisSource = WaveformModel::kMathChannelIndex + 1 + slot;
                        break;
                    }
                }
            }
        }
        if (axisSource < 0) return;
        // 混合焦点通道色与高亮浅蓝，一眼辨识当前 Y 轴刻度归属
        const QColor sc = sourceColor(axisSource);
        labelColor = QColor(
            qRound(sc.red() * 0.45 + 0xDC * 0.55),
            qRound(sc.green() * 0.45 + 0xE7 * 0.55),
            qRound(sc.blue() * 0.45 + 0xF5 * 0.55));
    }
    p.setPen(labelColor);
    const double vdiv = effectiveVerticalScale(axisSource);
    const double voff = effectiveVerticalOffset(axisSource);
    const int labelLeft = 24;
    const int labelWidth = qMax(26, r.left() - labelLeft - 5);
    for (int division = 0; division <= 8; ++division) {
        const int y = r.top() + division * r.height() / 8;
        const int boxTop = (division == 8) ? (y - 14) : ((division == 0) ? (y - 4) : (y - 9));
        double v = (4 - division) * vdiv - voff;
        if (std::abs(v) < qMax(1e-9, vdiv) * 1e-6) v = 0.0;
        p.drawText(QRect(labelLeft, boxTop, labelWidth, 18),
                   Qt::AlignRight | Qt::AlignVCenter | Qt::TextDontClip,
                   formatSignedAxisNumber(v, 4));
    }
}

void WaveformWidget::drawChannelBadges(QPainter &p)
{
    if (!m_model) return;
    QFont f(QStringLiteral("Consolas"));
    f.setPixelSize(11);
    p.setFont(f);
    const int y = height() - 23;
    int x = kPlotMargins.left();
    const int maxX = width() - 10;

    struct Badge {
        int ch;
        QString text;
        QColor color;
        bool visible = true;
    };
    QVector<Badge> badges;
    auto appendPosition = [this](QString &text, int ch) {
        if (!m_perChannelVertical || m_xyEnabled) return;
        const double position = effectiveVerticalOffset(ch);
        if (std::abs(position) < 0.0005) return;
        text += QStringLiteral(" %1%2%3")
                    .arg(position > 0.0 ? QStringLiteral("+") : QString(),
                         formatSignedAxisNumber(position), sourceUnit(ch));
    };

    if (m_recordReplay && m_replayRecord) {
        const quint32 recMask = m_replayRecord->info.channelMask;
        const int nch = qMin(m_model->numChannels(), 32);
        for (int ch = 0; ch < nch; ++ch) {
            if (!(recMask & (1u << ch))) continue;
            const auto &cd = m_model->channelInfo(ch);
            const bool vis = (m_channelMask & (1u << ch)) != 0;
            const QString chLabel = formatAnalogChannelLabel(ch);
            QString text;
            if (vis) {
                text = QStringLiteral("%1  %2/div")
                           .arg(chLabel,
                                ScopeDsp::formatSiValue(effectiveVerticalScale(ch), cd.unit, 3));
                appendPosition(text, ch);
            } else {
                text = QStringLiteral("%1 关").arg(chLabel);
            }
            badges.append({ch, text, cd.color, vis});
        }
    } else {
        for (int ch = 0; ch < m_model->numChannels(); ++ch) {
            if (!analogTraceVisible(ch)) continue;
            const auto &cd = m_model->channelInfo(ch);
            static const char *kCpl[] = {"DC", "AC", "GND"};
            QString text = QStringLiteral("%1  %2/div %3")
                               .arg(formatAnalogChannelLabel(ch),
                                    ScopeDsp::formatSiValue(effectiveVerticalScale(ch), cd.unit, 3),
                                    QString::fromLatin1(kCpl[qBound(0, static_cast<int>(cd.coupling), 2)]));
            if (std::abs(cd.probe - 1.0) > 1e-6)
                text += QStringLiteral(" %1×").arg(cd.probe, 0, 'g', 3);
            appendPosition(text, ch);
            badges.append({ch, text, cd.color, true});
        }
        if (mathTraceVisible()) {
            const int mathCh = WaveformModel::kMathChannelIndex;
            QString text = QStringLiteral("M1  %1/div").arg(effectiveVerticalScale(mathCh), 0, 'g', 3);
            appendPosition(text, mathCh);
            badges.append({mathCh, text, m_model->mathConfig().color, true});
        }
        for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
            if (!referenceTraceVisible(slot)) continue;
            const auto &ref = m_model->refWaveform(slot);
            const int refCh = WaveformModel::kMathChannelIndex + 1 + slot;
            QString text = ref.label;
            appendPosition(text, refCh);
            badges.append({refCh, text, ref.color, true});
        }
        if (serialDiffVisible()) {
            badges.append({-10, QStringLiteral("DIFF CH%1−CH%2").arg(m_serialCfg.chA).arg(m_serialCfg.chB),
                           QColor("#4CE09B"), true});
        }
    }

    const QFontMetrics metrics(p.font());
    const int gap = 6;
    int totalWidth = -gap;
    for (const auto &badge : badges)
        totalWidth += metrics.horizontalAdvance(badge.text) + 18 + gap;
    const int overflowWidth = totalWidth > maxX - x
        ? metrics.horizontalAdvance(QStringLiteral("+%1").arg(badges.size())) + 14 : 0;
    int index = 0;
    for (; index < badges.size(); ++index) {
        const auto &badge = badges.at(index);
        const int w = metrics.horizontalAdvance(badge.text) + 18;
        const int reserve = overflowWidth ? overflowWidth + gap : 0;
        if (x + w + reserve > maxX) break;
        const QRect box(x, y, w, 19);
        m_badgeHits.append({badge.ch, box});
        const bool focus = badge.visible && (badge.ch == m_focusChannel);
        if (!badge.visible) {
            p.setPen(QPen(QColor(0x2A, 0x3A, 0x4E), 1.0, Qt::DashLine));
            p.setBrush(QColor(0x0D, 0x14, 0x1F));
            p.drawRoundedRect(box, 4, 4);
            p.setPen(Qt::NoPen);
            p.setBrush(badge.color.darker(260));
            p.drawRoundedRect(QRect(box.left() + 4, box.top() + 4, 3, box.height() - 8), 1, 1);
            p.setPen(QColor(0x64, 0x74, 0x8B));
            p.drawText(box.adjusted(10, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft, badge.text);
        } else {
            p.setPen(QPen(focus ? badge.color : badge.color.darker(150), focus ? 1.5 : 1.0));
            p.setBrush(focus ? QColor(badge.color.red(), badge.color.green(), badge.color.blue(), 38)
                             : QColor(0x10, 0x19, 0x26));
            p.drawRoundedRect(box, 4, 4);
            p.setPen(Qt::NoPen);
            p.setBrush(badge.color);
            p.drawRoundedRect(QRect(box.left() + 4, box.top() + 4, 3, box.height() - 8), 1, 1);
            p.setPen(focus ? QColor(0xF1, 0xF5, 0xF9) : badge.color);
            p.drawText(box.adjusted(10, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft, badge.text);
        }
        x += w + gap;
    }
    if (index < badges.size()) {
        const QString count = QStringLiteral("+%1").arg(badges.size() - index);
        m_badgeOverflowRect = QRect(x, y, overflowWidth, 19);
        p.setPen(QColor("#3E546E"));
        p.setBrush(QColor("#101926"));
        p.drawRoundedRect(m_badgeOverflowRect, 4, 4);
        p.setPen(QColor("#A9BBCD"));
        p.drawText(m_badgeOverflowRect, Qt::AlignCenter, count);
        QStringList hidden;
        for (; index < badges.size(); ++index) hidden.append(badges.at(index).text);
        m_badgeOverflowText = hidden.join(QLatin1Char('\n'));
        x += overflowWidth + gap;
    }

    // "+" Quick Channel Selector Pill (TekScope / PicoScope 7 style)
    if (!m_recordReplay && x + 28 <= maxX) {
        m_addChannelHitRect = QRect(x, y, 24, 19);
        p.setPen(QPen(QColor(0x2C, 0x44, 0x5E), 1.0));
        p.setBrush(QColor(0x0E, 0x18, 0x26));
        p.drawRoundedRect(m_addChannelHitRect, 4, 4);
        p.setPen(QColor(0x7D, 0xD3, 0xFC));
        p.drawText(m_addChannelHitRect, Qt::AlignCenter, QStringLiteral("+"));
        x += 24 + gap;
    }

    if (maxX - x > 190) {
        QFont hintFont(QStringLiteral("Microsoft YaHei UI"));
        hintFont.setPixelSize(10);
        p.setFont(hintFont);
        p.setPen(QColor(0x52, 0x67, 0x80));
        const QString hint = m_recordReplay
            ? QStringLiteral("单击通道芯片显隐 · 滚轮调档位 · Shift+滚轮调偏置")
            : QStringLiteral("单击选中/调参 · 右键快捷卡片 · 滚轮调档位");
        p.drawText(QRect(x + 8, y, maxX - x - 8, 19), Qt::AlignRight | Qt::AlignVCenter, hint);
    }
}

void WaveformWidget::drawTimeReference(QPainter &p, const QRect &r, bool interactive)
{
    if (!m_model || (m_recordReplay ? !m_recordHasTrigger
                    : !m_model->capturePreview().received && !m_model->completedCapture().received && m_model->captureEndMs() <= 0.0))
        return;
    double endMs = 0.0, spanMs = 0.0;
    effectiveWindowBounds(endMs, spanMs, !interactive);
    if (spanMs <= 0.0) return;

    QFont f = p.font();
    f.setPointSize(8);
    p.setFont(f);

    if (endMs < 0.0) {
        if (interactive) {
            p.setPen(QColor("#F4BC73"));
            p.drawText(QRect(r.right() - 48, r.top() + 2, 44, 16), Qt::AlignRight | Qt::AlignVCenter,
                       QStringLiteral("T0 ▶"));
        }
        return;
    }
    if (endMs > spanMs + 1e-9) {
        if (interactive) {
            p.setPen(QColor("#F4BC73"));
            p.drawText(QRect(r.left() + 4, r.top() + 2, 44, 16), Qt::AlignLeft | Qt::AlignVCenter,
                       QStringLiteral("◀ T0"));
        }
        return;
    }

    const int x = r.right() - qRound((r.width() - 1) * endMs / spanMs);
    const QColor color("#F4BC73");
    p.setPen(QPen(color, 1, Qt::DashLine));
    p.drawLine(x, r.top(), x, r.bottom());

    QPolygon tri;
    tri << QPoint(x - 6, r.top()) << QPoint(x + 6, r.top()) << QPoint(x, r.top() + 9);
    p.setPen(color);
    p.setBrush(color);
    p.drawPolygon(tri);

    if (interactive) {
        const QRect lblRect(qBound(r.left() + 2, x + 6, r.right() - 22), r.top() + 1, 20, 15);
        p.drawText(lblRect, Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("T0"));
        m_t0HitRect = QRect(x - 10, r.top() - 4, 24, 22);
    }
}

double WaveformWidget::dataRightEdgeMs() const
{
    if (m_recordReplay)
        return m_recordDurationMs - m_recordTriggerMs;
    if (m_model && m_model->capturePreview().received && m_model->capturePreview().sampleRate > 0) {
        const auto &preview = m_model->capturePreview();
        return (double(preview.points) - preview.triggerPointExact) * 1000.0 / preview.sampleRate;
    }
    if (m_model && m_model->completedCapture().received && m_model->completedCapture().sampleRate > 0) {
        const auto &completed = m_model->completedCapture();
        return (double(completed.points) - completed.triggerPointExact) * 1000.0 / completed.sampleRate;
    }
    if (m_model && !m_model->completedCapture().received && m_model->totalPushed()) {
        const quint32 mask = m_channelMask;
        const int nch = qMin(m_model->numChannels(), 32);
        for (int ch = 0; ch < nch; ++ch) {
            if (!(mask & (1u << ch))) continue;
            const auto &channel = m_model->channel(ch);
            if (!channel.offlineData && channel.ring && channel.ring->indexed() && channel.sampleRate > 0)
                return m_model->totalPushed() * 1000.0 / channel.sampleRate;
        }
    }
    return m_model ? m_model->captureEndMs() : 0.0;
}

double WaveformWidget::visibleEndMs() const
{
    return dataRightEdgeMs() - m_timeOffsetMs;
}

void WaveformWidget::drawSeriesTrace(QPainter &p, const QRect &pr, const QVector<double> &vals,
                                     int beginIdx, int endIdx, double firstIdxExact, double spanPts,
                                     double vdiv, double voff, const QColor &color, bool overview,
                                     const QVector<double> *envMin, const QVector<double> *envMax)
{
    const int n = vals.size();
    const int lo = qBound(0, beginIdx, n);
    const int hi = qBound(lo, endIdx, n);
    if (hi - lo < 1 || spanPts <= 0.0 || vdiv <= 0.0) return;

    const double voltsToPixels = pr.height() / (8.0 * vdiv);
    const double pointsToPixels = (pr.width() - 1) / spanPts;
    const double yCenter = pr.center().y();

    // 包络色带（仅在包络模式且点数适中时绘制）
    if (!overview && envMin && envMax && envMin->size() == n && envMax->size() == n) {
        const int step = qMax(1, (hi - lo) / qMax(1, pr.width()));
        QPolygonF band;
        for (int i = lo; i < hi; i += step) {
            const double x = pr.left() + (double(i) - firstIdxExact) * pointsToPixels;
            const double yTop = yCenter - (envMax->at(i) + voff) * voltsToPixels;
            band << QPointF(x, yTop);
        }
        for (int i = hi - 1; i >= lo; i -= step) {
            const double x = pr.left() + (double(i) - firstIdxExact) * pointsToPixels;
            const double yBot = yCenter - (envMin->at(i) + voff) * voltsToPixels;
            band << QPointF(x, yBot);
        }
        QColor fillCol = color;
        fillCol.setAlpha(48);
        p.save();
        p.setPen(QPen(QColor(color.red(), color.green(), color.blue(), 110), 1.0));
        p.setBrush(fillCol);
        p.drawPolygon(band);
        p.restore();
    }

    QPolygonF trace;
    const int visCount = hi - lo;

    // 1) Sinc 插值（样点稀疏时自动启用平滑重构，或用户显式选择 Sinc）
    const bool autoSinc = m_phosphorGrading && (m_traceRenderMode != TraceRenderMode::Dots) &&
                          (visCount >= 3 && visCount <= pr.width() / 4);
    if (!overview && (m_traceRenderMode == TraceRenderMode::Sinc || autoSinc) &&
        visCount >= 2 && visCount <= pr.width() / 3) {
        const int subSteps = qBound(4, pr.width() / qMax(2, visCount * 2), 12);
        const QVector<QPointF> interp = ScopeDsp::interpolateSinc(vals, lo, hi - 1, subSteps, 8);
        trace.reserve(interp.size());
        for (const QPointF &pt : interp) {
            trace << QPointF(pr.left() + (pt.x() - firstIdxExact) * pointsToPixels,
                             yCenter - (pt.y() + voff) * voltsToPixels);
        }
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        if (m_phosphorGrading) {
            QColor glow = color;
            glow.setAlpha(46);
            p.setPen(QPen(glow, 3.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawPolyline(trace);
            const QColor hotCore(qMin(255, color.red() + 42),
                                 qMin(255, color.green() + 42),
                                 qMin(255, color.blue() + 42));
            p.setPen(QPen(hotCore, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        } else {
            p.setPen(QPen(color, 1.3));
        }
        p.drawPolyline(trace);
        // Deep zoom: overlay crisp sample anchor dots so actual ADC points remain unmistakable
        if (visCount <= pr.width() / 10) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(255, 255, 255, 220));
            for (int i = lo; i < hi; ++i) {
                const double sx = pr.left() + (double(i) - firstIdxExact) * pointsToPixels;
                const double sy = yCenter - (vals.at(i) + voff) * voltsToPixels;
                p.drawEllipse(QPointF(sx, sy), 2.1, 2.1);
            }
        }
        p.restore();
        return;
    }

    // 2) Dots 采样点模式
    if (!overview && m_traceRenderMode == TraceRenderMode::Dots && visCount <= pr.width() * 2) {
        p.save();
        for (int i = lo; i < hi; ++i) {
            const double x = pr.left() + (double(i) - firstIdxExact) * pointsToPixels;
            const double y = yCenter - (vals.at(i) + voff) * voltsToPixels;
            p.fillRect(QRectF(x - 1.5, y - 1.5, 3.0, 3.0), color);
        }
        p.restore();
        return;
    }

    // 3) 稠密像素列极值直绘（cosmetic 1px 笔绕过 QStroker，消除百万点/高密度折线卡顿）
    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QPen tracePen(color, 0);
    tracePen.setCosmetic(true);
    tracePen.setCapStyle(Qt::SquareCap);
    p.setPen(tracePen);

    const int yClampMin = pr.top() - 1;
    const int yClampMax = pr.bottom() + 1;
    if (visCount > pr.width() * 2 && pr.width() > 0 && pointsToPixels > 0.0) {
        const int w = pr.width();
        resetPixelColumnBuffer(w);
        bool hasLeft = false, hasRight = false;
        int leftCol = 0, leftTop = 0, leftBot = 0;
        int rightCol = 0, rightTop = 0, rightBot = 0;
        const double *vPtr = vals.constData();
        const double invScale = 1.0 / pointsToPixels;
        int i = lo;
        while (i < hi) {
            const int col = int(std::floor((double(i) - firstIdxExact) * pointsToPixels + 0.5));
            const double nextEdge = firstIdxExact + (double(col) + 0.5) * invScale;
            const int iEnd = qBound(i + 1, int(std::ceil(nextEdge)), hi);
            double gMin = vPtr[i];
            double gMax = gMin;
            for (int k = i + 1; k < iEnd; ++k) {
                const double v = vPtr[k];
                if (v < gMin) gMin = v;
                else if (v > gMax) gMax = v;
            }
            const int yA = qBound(yClampMin, qRound(yCenter - (gMin + voff) * voltsToPixels), yClampMax);
            const int yB = qBound(yClampMin, qRound(yCenter - (gMax + voff) * voltsToPixels), yClampMax);
            appendPixelColumnSample(col, qMin(yA, yB), qMax(yA, yB), w,
                                    hasLeft, leftCol, leftTop, leftBot,
                                    hasRight, rightCol, rightTop, rightBot);
            i = iEnd;
        }
        flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                          hasRight, rightCol, rightTop, rightBot);
        p.restore();
        return;
    }

    QPolygonF fTrace;
    fTrace.reserve(visCount);
    const double *vPtr = vals.constData();
    for (int i = lo; i < hi; ++i) {
        const double x = pr.left() + (double(i) - firstIdxExact) * pointsToPixels;
        const double y = qBound<double>(yClampMin, yCenter - (vPtr[i] + voff) * voltsToPixels, yClampMax);
        fTrace << QPointF(x, y);
    }
    if (!overview && m_phosphorGrading && fTrace.size() >= 2) {
        p.setRenderHint(QPainter::Antialiasing, true);
        QColor glow = color;
        glow.setAlpha(44);
        p.setPen(QPen(glow, 3.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPolyline(fTrace);
        const QColor hotCore(qMin(255, color.red() + 36),
                             qMin(255, color.green() + 36),
                             qMin(255, color.blue() + 36));
        p.setPen(QPen(hotCore, 1.45, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPolyline(fTrace);
    } else if (fTrace.size() == 1) {
        p.drawPoint(fTrace.first().toPoint());
    } else if (!fTrace.isEmpty()) {
        p.drawPolyline(fTrace);
    }
    p.restore();
}

bool WaveformWidget::offlineCondCacheKeyMatches(int ch, quint64 dataVersion, int bwLimitHz) const
{
    const auto it = m_offlineCondCache.constFind(ch);
    if (it == m_offlineCondCache.cend()) return false;
    return it->dataVersion == dataVersion && it->bwLimitHz == bwLimitHz;
}

const WaveformWidget::OfflineCondCacheEntry &
WaveformWidget::ensureOfflineCondCache(int ch, const ChannelData &info) const
{
    static constexpr int kMaxFullOfflineCachePoints = 262144;
    const int sampleCount = info.samples.size();
    const ChannelConditionParams cparams = info.conditionParams(info.hwAcCoupled);
    const int acqMode = int(m_model ? m_model->acqProcessMode() : AcqProcessMode::Sample);
    auto &entry = m_offlineCondCache[ch];
    const qint16 firstS = sampleCount > 0 ? info.samples.first() : 0;
    const qint16 lastS = sampleCount > 0 ? info.samples.last() : 0;
    const quint64 modelVer = m_model ? m_model->dataVersion() : 0;
    const bool hit = (entry.dataPtr == info.samples.constData() &&
                      entry.dataVersion == modelVer &&
                      entry.size == sampleCount &&
                      entry.firstSample == firstS &&
                      entry.lastSample == lastS &&
                      entry.acqMode == acqMode &&
                      entry.coupling == int(cparams.coupling) &&
                      qFuzzyCompare(1.0 + entry.rangeVpp, 1.0 + cparams.rangeVpp) &&
                      qFuzzyCompare(1.0 + entry.probe, 1.0 + cparams.probe) &&
                      qFuzzyCompare(1.0 + entry.offsetV, 1.0 + cparams.offsetV) &&
                      entry.bwLimitHz == cparams.bwLimitHz &&
                      qFuzzyCompare(1.0 + entry.sampleRate, 1.0 + cparams.sampleRate) &&
                      entry.cardRange == cparams.cardRange &&
                      entry.inverted == cparams.inverted &&
                      entry.hwAcCoupled == cparams.hardwareAcApplied);
    if (hit) return entry;

    entry.dataPtr = info.samples.constData();
    entry.dataVersion = modelVer;
    entry.size = sampleCount;
    entry.firstSample = firstS;
    entry.lastSample = lastS;
    entry.acqMode = acqMode;
    entry.coupling = int(cparams.coupling);
    entry.rangeVpp = cparams.rangeVpp;
    entry.probe = cparams.probe;
    entry.offsetV = cparams.offsetV;
    entry.bwLimitHz = cparams.bwLimitHz;
    entry.sampleRate = cparams.sampleRate;
    entry.cardRange = cparams.cardRange;
    entry.inverted = cparams.inverted;
    entry.hwAcCoupled = cparams.hardwareAcApplied;

    if (sampleCount <= kMaxFullOfflineCachePoints) {
        QVector<double> fullPhys = ScopeDsp::conditionSamples(info.samples.constData(), sampleCount, cparams);
        if (m_model && m_model->acqProcessMode() == AcqProcessMode::HiRes)
            fullPhys = ScopeDsp::applyHiRes(fullPhys, qBound(4, fullPhys.size() / 400, 16));
        entry.phys = std::move(fullPhys);
        entry.isFullPhys = true;
        entry.hasMeanCode = false;
        entry.meanCode = 0.0;
        QVector<CapturePreviewPeak>().swap(entry.peaksL1);
        QVector<CapturePreviewPeak>().swap(entry.peaksL2);
    } else {
        // 大深度缓冲（> 256K，如 1M–64M 点）：绝不常驻全长 double 副本（避免 2–8 GB 内存暴涨），
        // 仅构建紧凑的 qint16 多级极值金字塔并缓存软件 AC 均值，绘制/光标时仅按需调理可见视窗。
        QVector<double>().swap(entry.phys);
        entry.isFullPhys = false;
        const qint16 *sPtr = info.samples.constData();
        entry.peaksL1.clear();
        entry.peaksL1.reserve((sampleCount + CapturePreview::blockPoints - 1) / CapturePreview::blockPoints);
        qint64 sumCode = 0;
        for (int i = 0; i < sampleCount; i += CapturePreview::blockPoints) {
            const int blkLen = qMin(CapturePreview::blockPoints, sampleCount - i);
            qint16 mn = 0, mx = 0;
            int minPt = i, maxPt = i;
            ScopeSimd::blockPeak64(sPtr + i, i, blkLen, mn, minPt, mx, maxPt, sumCode);
            entry.peaksL1.append({minPt, maxPt, mn, mx});
        }
        CapturePreview::buildL2Peaks(entry.peaksL1, entry.peaksL2);
        entry.meanCode = sampleCount > 0 ? (double(sumCode) / double(sampleCount)) : 0.0;
        entry.hasMeanCode = (sampleCount > 0);
    }
    return entry;
}

void WaveformWidget::conditionLocalSlice(const qint16 *raw, int totalSize, int visBegin, int visEnd,
                                         const ChannelConditionParams &cparams, AcqProcessMode acqMode,
                                         bool hasGlobalMean, double globalMeanCode,
                                         QVector<double> &outPhys, int &outOffset)
{
    if (!raw || totalSize <= 0 || visEnd <= visBegin) {
        outPhys.clear();
        outOffset = 0;
        return;
    }
    int settle = 0;
    if (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) {
        const double tau = 3.0 * cparams.sampleRate / double(cparams.bwLimitHz);
        settle = qBound(64, int(std::ceil(tau)), 16384);
    } else if (acqMode == AcqProcessMode::HiRes) {
        settle = 32;
    }
    const int sliceLo = qMax(0, visBegin - settle);
    const int sliceHi = qMin(totalSize, visEnd + 16);
    const int cnt = sliceHi - sliceLo;
    outOffset = sliceLo;
    outPhys.resize(cnt);

    if (cparams.coupling == CouplingMode::GND) {
        std::fill(outPhys.begin(), outPhys.end(), 0.0);
        return;
    }
    const double scale = ScopeDsp::effectiveScale(cparams);
    const bool softAc = (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied);
    const qint16 *ptr = raw + sliceLo;
    if (softAc) {
        double mean = globalMeanCode;
        if (!hasGlobalMean) {
            double sum = 0.0;
            for (int i = 0; i < cnt; ++i) sum += double(ptr[i]);
            mean = sum / double(cnt);
        }
        for (int i = 0; i < cnt; ++i)
            outPhys[i] = (double(ptr[i]) - mean) * scale;
    } else {
        const double off = cparams.offsetV;
        for (int i = 0; i < cnt; ++i)
            outPhys[i] = double(ptr[i]) * scale + off;
    }
    if (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0)
        ScopeDsp::applyLowPassInPlace(outPhys, double(cparams.bwLimitHz), cparams.sampleRate);
    if (acqMode == AcqProcessMode::HiRes) {
        const int boxW = qBound(4, totalSize / 400, 16);
        outPhys = ScopeDsp::applyHiRes(outPhys, boxW);
    }
}

void WaveformWidget::drawPeaksTrace(QPainter &p, const QRect &pr,
                                    const QVector<CapturePreviewPeak> &peaks, int blockSize,
                                    int begin, int end, double left, double span,
                                    double adcScale, double offsetV, bool grounded, bool softAc, double meanCode,
                                    double vdiv, double voff, const QColor &color) const
{
    if (peaks.isEmpty() || blockSize <= 0 || pr.width() <= 0 || span <= 0.0 || vdiv <= 0.0)
        return;
    const int firstBlk = qBound(0, begin / blockSize, peaks.size());
    const int last = qBound(firstBlk, (end + blockSize - 1) / blockSize, peaks.size());
    if (firstBlk >= last) return;

    const double voltsToPixels = pr.height() / (8.0 * vdiv);
    const double pointsToPixels = (pr.width() - 1) / span;
    const double yCenter = pr.center().y();
    const int yClampMin = pr.top() - 1;
    const int yClampMax = pr.bottom() + 1;
    const int w = pr.width();

    auto sampleVoltage = [&](qint16 s) -> double {
        if (grounded) return 0.0;
        return softAc ? ((double(s) - meanCode) * adcScale) : (double(s) * adcScale + offsetV);
    };

    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QPen pen(color, 0);
    pen.setCosmetic(true);
    pen.setCapStyle(Qt::SquareCap);
    p.setPen(pen);

    resetPixelColumnBuffer(w);
    bool hasLeft = false, hasRight = false;
    int leftCol = 0, leftTop = 0, leftBot = 0;
    int rightCol = 0, rightTop = 0, rightBot = 0;
    const int stride = qMax(1, (last - firstBlk + w - 1) / w);
    const CapturePreviewPeak *pkPtr = peaks.constData();
    for (int first = firstBlk; first < last; first += stride) {
        CapturePreviewPeak peak = pkPtr[first];
        const int grpEnd = qMin(first + stride, last);
        for (int i = first + 1; i < grpEnd; ++i) {
            const auto &other = pkPtr[i];
            if (other.minimum < peak.minimum) { peak.minimum = other.minimum; peak.minimumPoint = other.minimumPoint; }
            if (other.maximum > peak.maximum) { peak.maximum = other.maximum; peak.maximumPoint = other.maximumPoint; }
        }
        const int yA = qBound(yClampMin, qRound(yCenter - (sampleVoltage(peak.minimum) + voff) * voltsToPixels), yClampMax);
        const int yB = qBound(yClampMin, qRound(yCenter - (sampleVoltage(peak.maximum) + voff) * voltsToPixels), yClampMax);
        const int colA = int(std::floor((double(peak.minimumPoint) - left) * pointsToPixels + 0.5));
        const int colB = int(std::floor((double(peak.maximumPoint) - left) * pointsToPixels + 0.5));
        if (colA == colB) {
            appendPixelColumnSample(colA, qMin(yA, yB), qMax(yA, yB), w,
                                    hasLeft, leftCol, leftTop, leftBot,
                                    hasRight, rightCol, rightTop, rightBot);
        } else {
            appendPixelColumnSample(colA, yA, yA, w,
                                    hasLeft, leftCol, leftTop, leftBot,
                                    hasRight, rightCol, rightTop, rightBot);
            appendPixelColumnSample(colB, yB, yB, w,
                                    hasLeft, leftCol, leftTop, leftBot,
                                    hasRight, rightCol, rightTop, rightBot);
        }
    }
    flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                      hasRight, rightCol, rightTop, rightBot);
    p.restore();
}

void WaveformWidget::drawChannel(QPainter &p, const QRect &pr, int ch, bool overview)
{
    if (m_recordReplay) {
        if (m_replayRecord) drawRecordChannel(p, pr, ch, overview);
        return;
    }
    if (m_model->capturePreview().received) {
        drawCapture(p, pr, ch, true, overview);
        return;
    }
    if (m_model->completedCapture().received) {
        drawCapture(p, pr, ch, false, overview);
        return;
    }
    const ChannelData &info = m_model->channelInfo(ch);
    if (!info.offlineData && info.ring && info.ring->indexed()) {
        drawIndexedChannel(p, pr, ch, overview);
        return;
    }
    if (info.sampleRate <= 0.0 || m_timeScaleMs <= 0.0) return;
    if (pr.width() <= 0) return;

    const double vdiv = effectiveVerticalScale(ch);
    const double voff = effectiveVerticalOffset(ch);
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, overview);
    const double winSpanPts = qMax(1e-6, info.sampleRate * winSpanMs / 1000.0);
    const double dataEnd = dataRightEdgeMs();

    if (info.offlineData && !info.samples.isEmpty()) {
        const int sampleCount = info.samples.size();
        const auto &entry = ensureOfflineCondCache(ch, info);

        const double rightExact = double(sampleCount) + (winEndMs - dataEnd) * info.sampleRate / 1000.0;
        const double leftExact = rightExact - winSpanPts;
        const int visBegin = qBound(0, int(std::floor(leftExact)) - 1, sampleCount);
        const int visEnd = qBound(visBegin, int(std::ceil(rightExact)) + 2, sampleCount);
        if (visEnd - visBegin < 2) return;

        if (entry.isFullPhys) {
            drawSeriesTrace(p, pr, entry.phys, visBegin, visEnd, leftExact, winSpanPts, vdiv, voff, info.color, overview);
            return;
        }

        const ChannelConditionParams cparams = info.conditionParams(info.hwAcCoupled);
        const AcqProcessMode acqMode = m_model ? m_model->acqProcessMode() : AcqProcessMode::Sample;
        const bool needCondFilter = (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) ||
                                    (acqMode == AcqProcessMode::HiRes);
        const bool softAc = (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied);
        const bool grounded = (cparams.coupling == CouplingMode::GND);
        const double adcScale = ScopeDsp::effectiveScale(cparams);

        // 大深度视窗局部调理或极值金字塔直绘（零 GB 内存分配）
        if (winSpanPts > double(pr.width()) * CapturePreview::blockPoints && !entry.peaksL1.isEmpty()) {
            const int l2Block = CapturePreview::blockPoints * CapturePreview::l2GroupSize;
            if (winSpanPts > double(pr.width()) * l2Block && !entry.peaksL2.isEmpty()) {
                drawPeaksTrace(p, pr, entry.peaksL2, l2Block, visBegin, visEnd, leftExact, winSpanPts,
                               adcScale, cparams.offsetV, grounded, softAc, entry.meanCode, vdiv, voff, info.color);
            } else {
                drawPeaksTrace(p, pr, entry.peaksL1, CapturePreview::blockPoints, visBegin, visEnd, leftExact, winSpanPts,
                               adcScale, cparams.offsetV, grounded, softAc, entry.meanCode, vdiv, voff, info.color);
            }
            return;
        }

        if (!needCondFilter && m_traceRenderMode == TraceRenderMode::Linear &&
            (visEnd - visBegin) > pr.width() * 2) {
            // 直接基于紧凑 qint16 计算像素列极值，不分配 QVector<double>
            p.save();
            p.setRenderHint(QPainter::Antialiasing, false);
            QPen tracePen(info.color, 0);
            tracePen.setCosmetic(true);
            tracePen.setCapStyle(Qt::SquareCap);
            p.setPen(tracePen);
            const double voltsToPixels = pr.height() / (8.0 * vdiv);
            const double pointsToPixels = (pr.width() - 1) / winSpanPts;
            const double yCenter = pr.center().y();
            const int yClampMin = pr.top() - 1;
            const int yClampMax = pr.bottom() + 1;
            const int w = pr.width();
            resetPixelColumnBuffer(w);
            bool hasLeft = false, hasRight = false;
            int leftCol = 0, leftTop = 0, leftBot = 0;
            int rightCol = 0, rightTop = 0, rightBot = 0;
            const qint16 *sPtr = info.samples.constData();
            const double invScale = 1.0 / pointsToPixels;
            const double yPerCode = grounded ? 0.0 : (adcScale * voltsToPixels);
            const double yBase = grounded
                ? (yCenter - voff * voltsToPixels)
                : (softAc ? (yCenter - (voff - entry.meanCode * adcScale) * voltsToPixels)
                          : (yCenter - (cparams.offsetV + voff) * voltsToPixels));
            int i = visBegin;
            while (i < visEnd) {
                const int col = int(std::floor((double(i) - leftExact) * pointsToPixels + 0.5));
                const double nextEdge = leftExact + (double(col) + 0.5) * invScale;
                const int iEnd = qBound(i + 1, int(std::ceil(nextEdge)), visEnd);
                qint16 sMin = 0, sMax = 0;
                ScopeSimd::minMaxI16(sPtr + i, iEnd - i, sMin, sMax);
                const int yA = qBound(yClampMin, qRound(yBase - double(sMin) * yPerCode), yClampMax);
                const int yB = qBound(yClampMin, qRound(yBase - double(sMax) * yPerCode), yClampMax);
                appendPixelColumnSample(col, qMin(yA, yB), qMax(yA, yB), w,
                                        hasLeft, leftCol, leftTop, leftBot,
                                        hasRight, rightCol, rightTop, rightBot);
                i = iEnd;
            }
            flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                              hasRight, rightCol, rightTop, rightBot);
            p.restore();
            return;
        }

        QVector<double> slicePhys;
        int sliceOffset = 0;
        conditionLocalSlice(info.samples.constData(), sampleCount, visBegin, visEnd,
                            cparams, acqMode, entry.hasMeanCode, entry.meanCode,
                            slicePhys, sliceOffset);
        if (slicePhys.isEmpty()) return;
        const int localBegin = qBound(0, visBegin - sliceOffset, slicePhys.size());
        const int localEnd = qBound(localBegin, visEnd - sliceOffset, slicePhys.size());
        if (localEnd - localBegin < 2) return;
        drawSeriesTrace(p, pr, slicePhys, localBegin, localEnd,
                        leftExact - double(sliceOffset), winSpanPts, vdiv, voff, info.color, overview);
        return;
    }

    const int totalPts = (!info.offlineData && info.ring && info.ring->available() > 0)
        ? int(info.ring->available())
        : info.samples.size();
    if (totalPts < 2) return;

    const double rightExact = double(totalPts) + (winEndMs - dataEnd) * info.sampleRate / 1000.0;
    const double leftExact = rightExact - winSpanPts;
    const int sliceBegin = qBound(0, int(std::floor(leftExact)) - 1, totalPts);
    const int sliceEnd = qBound(sliceBegin, int(std::ceil(rightExact)) + 2, totalPts);
    const int sliceCount = sliceEnd - sliceBegin;
    if (sliceCount < 2) return;

    if (!info.offlineData && info.ring && info.ring->available() > 0) {
        const ChannelConditionParams cparams = info.conditionParams(info.hwAcCoupled);
        const AcqProcessMode acqMode = m_model ? m_model->acqProcessMode() : AcqProcessMode::Sample;
        const bool needCondFilter = (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) ||
                                    (acqMode == AcqProcessMode::HiRes);
        const bool softAc = (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied);
        if (!needCondFilter && !softAc && m_traceRenderMode == TraceRenderMode::Linear &&
            sliceCount > pr.width() * 2 && pr.width() > 0) {
            // 零分配金字塔直绘（利用 SpscRingI16 增量 L1/L2 极值金字塔）
            const auto &ring = *info.ring;
            const quint64 ringHead = ring.totalWritten();
            const quint32 ringAvail = ring.available();
            const int availPts = int(ringAvail);
            if (availPts >= 2) {
                const int safeBegin = qBound(0, sliceBegin, availPts);
                const int safeEnd = qBound(safeBegin, sliceEnd, availPts);
                if (safeEnd - safeBegin >= 2) {
                    const quint64 storageBase = ringHead - quint64(ringAvail);
                    const bool grounded = (cparams.coupling == CouplingMode::GND);
                    const double adcScale = ScopeDsp::effectiveScale(cparams);
                    const double voltsToPixels = pr.height() / (8.0 * vdiv);
                    const double pointsToPixels = (pr.width() - 1) / winSpanPts;
                    const double yCenter = pr.center().y();
                    const int yClampMin = pr.top() - 1;
                    const int yClampMax = pr.bottom() + 1;
                    const int w = pr.width();
                    const double yPerCode = grounded ? 0.0 : (adcScale * voltsToPixels);
                    const double yBase = grounded
                        ? (yCenter - voff * voltsToPixels)
                        : (yCenter - (cparams.offsetV + voff) * voltsToPixels);

                    p.save();
                    p.setRenderHint(QPainter::Antialiasing, false);
                    QPen tracePen(info.color, 0);
                    tracePen.setCosmetic(true);
                    tracePen.setCapStyle(Qt::SquareCap);
                    p.setPen(tracePen);
                    resetPixelColumnBuffer(w);
                    bool hasLeft = false, hasRight = false;
                    int leftCol = 0, leftTop = 0, leftBot = 0;
                    int rightCol = 0, rightTop = 0, rightBot = 0;
                    const double invScale = 1.0 / pointsToPixels;
                    int i = safeBegin;
                    while (i < safeEnd) {
                        const int col = int(std::floor((double(i) - leftExact) * pointsToPixels + 0.5));
                        const double nextEdge = leftExact + (double(col) + 0.5) * invScale;
                        const int iEnd = qBound(i + 1, int(std::ceil(nextEdge)), safeEnd);
                        qint16 sMin = 0, sMax = 0;
                        ring.storageRangeMinMax(storageBase + quint64(i), storageBase + quint64(iEnd), sMin, sMax);
                        const int yA = qBound(yClampMin, qRound(yBase - double(sMin) * yPerCode), yClampMax);
                        const int yB = qBound(yClampMin, qRound(yBase - double(sMax) * yPerCode), yClampMax);
                        appendPixelColumnSample(col, qMin(yA, yB), qMax(yA, yB), w,
                                                hasLeft, leftCol, leftTop, leftBot,
                                                hasRight, rightCol, rightTop, rightBot);
                        i = iEnd;
                    }
                    flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                                      hasRight, rightCol, rightTop, rightBot);
                    p.restore();
                    return;
                }
            }
        }
    }

    QVector<qint16> raw;
    if (!info.offlineData && info.ring && info.ring->available() > 0) {
        raw.resize(sliceCount);
        const quint64 backPts = quint64(qMax(0, totalPts - sliceEnd));
        raw.resize(int(info.ring->readWindowBack(raw.data(), quint32(sliceCount), backPts)));
    } else {
        raw = info.samples.mid(sliceBegin, sliceCount);
    }
    if (raw.size() < 2) return;

    QVector<double> phys = ScopeDsp::conditionSamples(
        raw.constData(), raw.size(), info.conditionParams(info.hwAcCoupled));
    if (m_model->acqProcessMode() == AcqProcessMode::HiRes)
        phys = ScopeDsp::applyHiRes(phys, qBound(4, phys.size() / 400, 16));

    drawSeriesTrace(p, pr, phys, 0, phys.size(), leftExact - double(sliceBegin), winSpanPts, vdiv, voff, info.color, overview);
}

void WaveformWidget::drawIndexedChannel(QPainter &p, const QRect &pr, int ch, bool overview)
{
    const auto &channel = m_model->channel(ch);
    if (!channel.ring) return;
    const auto &ring = *channel.ring;
    const double rate = channel.sampleRate;
    if (rate <= 0) return;
    const quint64 timelineEnd = qMax(m_model->totalPushed(), ring.endPoint());
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, overview);
    const double fullEndMs = visibleEndMs();
    const double offsetFromEnd = m_timeOffsetMs + (fullEndMs - winEndMs);
    const double width = winSpanMs * rate / 1000.0;
    const double right = double(timelineEnd) - offsetFromEnd * rate / 1000.0;
    const double left = right - width;
    const quint64 rFirst = quint64(qBound(0.0, std::floor(left), double(timelineEnd)));
    const quint64 rEnd = quint64(qBound(0.0, std::ceil(right), double(timelineEnd)));
    if (rEnd <= rFirst) return;

    const double scale = ScopeDsp::effectiveScale(channel.conditionParams(channel.hwAcCoupled));
    const double vdiv = effectiveVerticalScale(ch);
    const double voff = effectiveVerticalOffset(ch);
    const double yScale = pr.height() / (8.0 * vdiv);
    const double xScale = (pr.width() - 1) / width;
    const double yCenter = pr.center().y();
    const int yClampMin = pr.top() - 1;
    const int yClampMax = pr.bottom() + 1;
    const int plotW = pr.width();
    const bool grounded = (channel.coupling == CouplingMode::GND);
    const int step = qMax(1, int(qMin(double(ring.capacity()), std::ceil(width / qMax(1, plotW)))));

    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QPen tracePen(channel.color, 0);
    tracePen.setCosmetic(true);
    tracePen.setCapStyle(Qt::SquareCap);
    p.setPen(tracePen);

    ring.pointSpansInto(rFirst, rEnd, m_spanScratch);
    const double yPerCode = grounded ? 0.0 : (scale * yScale);
    const double yBase = grounded
        ? (yCenter - voff * yScale)
        : (yCenter - (channel.offsetV + voff) * yScale);

    for (const auto &span : m_spanScratch) {
        const int count = int(span.end - span.first);
        if (count <= 0) continue;

        // 1:1 实时连续视窗（每像素 <= 1 点）：严格逐点原样绘制，绝不做 min/max 抽样
        if (step <= 1 || count <= plotW * 2) {
            QPolygon iTrace;
            iTrace.reserve(count);
            for (int i = 0; i < count; ++i) {
                const qint16 s = ring.sampleAtStorage(span.storage + i);
                const int x = qRound(pr.left() + (double(span.first) + i - left) * xScale);
                const int y = qBound(yClampMin, qRound(yBase - double(s) * yPerCode), yClampMax);
                iTrace << QPoint(x, y);
            }
            if (iTrace.size() == 1) p.drawPoint(iTrace.first());
            else if (!iTrace.isEmpty()) p.drawPolyline(iTrace);
            continue;
        }

        // 高压缩比视图（> 2 点/像素）：使用两级极值金字塔 O(1) 像素列极值查询（零漏脉冲，50x–500x 提速）
        resetPixelColumnBuffer(plotW);
        bool hasLeft = false, hasRight = false;
        int leftCol = 0, leftTop = 0, leftBot = 0;
        int rightCol = 0, rightTop = 0, rightBot = 0;
        const double invScale = 1.0 / xScale;
        const double spanFirst = double(span.first);
        int i = 0;
        while (i < count) {
            const int col = int(std::floor((spanFirst + i - left) * xScale + 0.5));
            const double nextEdge = (left - spanFirst) + (double(col) + 0.5) * invScale;
            const int iEnd = qBound(i + 1, int(std::ceil(nextEdge)), count);
            qint16 sMin = 0, sMax = 0;
            ring.storageRangeMinMax(span.storage + quint64(i), span.storage + quint64(iEnd), sMin, sMax);
            const int yA = qBound(yClampMin, qRound(yBase - double(sMin) * yPerCode), yClampMax);
            const int yB = qBound(yClampMin, qRound(yBase - double(sMax) * yPerCode), yClampMax);
            appendPixelColumnSample(col, qMin(yA, yB), qMax(yA, yB), plotW,
                                    hasLeft, leftCol, leftTop, leftBot,
                                    hasRight, rightCol, rightTop, rightBot);
            i = iEnd;
        }
        flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                          hasRight, rightCol, rightTop, rightBot);
    }
    p.restore();
}

void WaveformWidget::drawCapture(QPainter &p, const QRect &pr, int ch, bool receiving, bool overview)
{
    const auto &preview = receiving ? m_model->capturePreview() : m_model->completedCapture();
    if (!(preview.mask & (1u << ch))) return;
    const auto &channel = m_model->channel(ch);
    if (!receiving && channel.samples.isEmpty()) return;
    if (pr.width() <= 0 || preview.sampleRate == 0) return;

    const int availPoints = receiving ? preview.received : qMin(preview.received, channel.samples.size());
    if (availPoints <= 0) return;

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, overview);
    const double trigExact = receiving ? double(preview.triggerPoint) : preview.triggerPointExact;
    const double span = winSpanMs * preview.sampleRate / 1000.0;
    if (span <= 0.0) return;
    const double right = trigExact + winEndMs * preview.sampleRate / 1000.0;
    const double left = right - span;
    const int begin = int(qBound(0.0, std::floor(left) - 1.0, double(availPoints)));
    const int end = int(qBound(0.0, std::ceil(right) + 2.0, double(availPoints)));
    if (begin >= end) return;

    const double vdiv = effectiveVerticalScale(ch);
    const double voff = effectiveVerticalOffset(ch);

    // 非接收预览态下使用已调理/平均/HiRes/包络缓存（Average / HiRes / Envelope 模式）
    if (!receiving && !channel.processedSamples.isEmpty() && span <= double(pr.width()) * CapturePreview::blockPoints) {
        bool hasEnv = false;
        QVector<double> vals;
        if (m_model->getProcessedSeries(ch, vals, &hasEnv)) {
            drawSeriesTrace(p, pr, vals, begin, end, left, span, vdiv, voff, channel.color, overview,
                            hasEnv ? &channel.envelopeMin : nullptr,
                            hasEnv ? &channel.envelopeMax : nullptr);
            return;
        }
    }

    ChannelConditionParams cparams = channel.conditionParams((preview.hwAcMask & (1u << ch)) != 0,
                                                             preview.sampleRate);
    cparams.rangeVpp = VoltageConverter::nominalRangeForCode(preview.channels.range_code[ch]);
    cparams.cardRange = preview.cardRange;
    const double adcScale = ScopeDsp::effectiveScale(cparams);
    const bool grounded = (cparams.coupling == CouplingMode::GND);
    const bool softAc = (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied);
    const bool hasMean = preview.hasMeanCode[ch];
    const double meanCode = preview.meanCode[ch];
    const bool needFilter = !receiving && (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0);

    const int blockSize = CapturePreview::blockPoints;
    if (span <= double(pr.width()) * blockSize) {
        if (needFilter || (!receiving && !overview && m_traceRenderMode != TraceRenderMode::Linear)) {
            QVector<double> slicePhys;
            int sliceOffset = 0;
            conditionLocalSlice(channel.samples.constData(), availPoints, begin, end,
                                cparams, m_model->acqProcessMode(), hasMean, meanCode,
                                slicePhys, sliceOffset);
            if (!slicePhys.isEmpty()) {
                const int localBegin = qBound(0, begin - sliceOffset, slicePhys.size());
                const int localEnd = qBound(localBegin, end - sliceOffset, slicePhys.size());
                if (localEnd > localBegin) {
                    drawSeriesTrace(p, pr, slicePhys, localBegin, localEnd,
                                    left - double(sliceOffset), span, vdiv, voff, channel.color, overview);
                }
            }
            return;
        }

        const qint16 *samples = nullptr;
        if (receiving) {
            if (!channel.ring) return;
            const auto &ring = *channel.ring;
            const quint32 available = ring.available();
            if (available < quint32(end)) return;
            m_drawSamples.resize(end - begin);
            ring.readWindowBack(m_drawSamples.data(), m_drawSamples.size(), available - end);
            samples = m_drawSamples.constData();
        } else {
            samples = channel.samples.constData() + begin;
        }

        const double voltsToPixels = pr.height() / (8.0 * vdiv);
        const double pointsToPixels = (pr.width() - 1) / span;
        const double yCenter = pr.center().y();
        const int yClampMin = pr.top() - 1;
        const int yClampMax = pr.bottom() + 1;
        const int visCount = end - begin;
        auto sampleVoltage = [&](qint16 s) -> double {
            if (grounded) return 0.0;
            return softAc ? ((double(s) - meanCode) * adcScale) : (double(s) * adcScale + channel.offsetV);
        };

        p.save();
        p.setRenderHint(QPainter::Antialiasing, false);
        QPen pen(channel.color, 0);
        pen.setCosmetic(true);
        pen.setCapStyle(Qt::SquareCap);
        p.setPen(pen);

        if (visCount > pr.width() * 2 && pointsToPixels > 0.0) {
            const int w = pr.width();
            resetPixelColumnBuffer(w);
            bool hasLeft = false, hasRight = false;
            int leftCol = 0, leftTop = 0, leftBot = 0;
            int rightCol = 0, rightTop = 0, rightBot = 0;
            const double invScale = 1.0 / pointsToPixels;
            const double yPerCode = grounded ? 0.0 : (adcScale * voltsToPixels);
            const double yBase = grounded
                ? (yCenter - voff * voltsToPixels)
                : (softAc ? (yCenter - (voff - meanCode * adcScale) * voltsToPixels)
                          : (yCenter - (channel.offsetV + voff) * voltsToPixels));
            int i = 0;
            while (i < visCount) {
                const int col = int(std::floor((double(begin + i) - left) * pointsToPixels + 0.5));
                const double nextEdge = (left - double(begin)) + (double(col) + 0.5) * invScale;
                const int iEnd = qBound(i + 1, int(std::ceil(nextEdge)), visCount);
                qint16 sMin = 0, sMax = 0;
                ScopeSimd::minMaxI16(samples + i, iEnd - i, sMin, sMax);
                const int yA = qBound(yClampMin, qRound(yBase - double(sMin) * yPerCode), yClampMax);
                const int yB = qBound(yClampMin, qRound(yBase - double(sMax) * yPerCode), yClampMax);
                appendPixelColumnSample(col, qMin(yA, yB), qMax(yA, yB), w,
                                        hasLeft, leftCol, leftTop, leftBot,
                                        hasRight, rightCol, rightTop, rightBot);
                i = iEnd;
            }
            flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                              hasRight, rightCol, rightTop, rightBot);
        } else {
            QPolygon iTrace;
            iTrace.reserve(visCount);
            for (int i = 0; i < visCount; ++i) {
                const int x = qRound(pr.left() + (double(begin + i) - left) * pointsToPixels);
                const int y = qBound(yClampMin, qRound(yCenter - (sampleVoltage(samples[i]) + voff) * voltsToPixels), yClampMax);
                iTrace << QPoint(x, y);
            }
            if (iTrace.size() == 1) p.drawPoint(iTrace.first());
            else if (!iTrace.isEmpty()) p.drawPolyline(iTrace);
        }
        p.restore();
        return;
    }

    const int l2Block = blockSize * CapturePreview::l2GroupSize;
    if (span > double(pr.width()) * l2Block && !preview.peaksL2[ch].isEmpty()) {
        drawPeaksTrace(p, pr, preview.peaksL2[ch], l2Block, begin, end, left, span,
                       adcScale, channel.offsetV, grounded, softAc, meanCode, vdiv, voff, channel.color);
    } else {
        drawPeaksTrace(p, pr, preview.peaks[ch], blockSize, begin, end, left, span,
                       adcScale, channel.offsetV, grounded, softAc, meanCode, vdiv, voff, channel.color);
    }
}

void WaveformWidget::drawMathAndRefs(QPainter &p, const QRect &pr, bool overview)
{
    if (!m_model || m_recordReplay || m_model->capturePreview().received) return;

    // 1) Math M1（复用 cachedMathSeries，避免每帧重算 262K 点 Math）
    const auto &mc = m_model->mathConfig();
    if (mc.enabled) {
        double rate = 0.0;
        const QVector<double> &mvals = cachedMathSeries(&rate);
        if (mvals.size() >= 2 && rate > 0.0) {
            const auto &completed = m_model->completedCapture();
            double winEndMs = 0.0, winSpanMs = 0.0;
            effectiveWindowBounds(winEndMs, winSpanMs, overview);
            const double span = winSpanMs * rate / 1000.0;
            const double right = completed.received
                ? (completed.triggerPointExact + winEndMs * rate / 1000.0)
                : (double(mvals.size()) + (winEndMs - dataRightEdgeMs()) * rate / 1000.0);
            const double left = right - span;
            const int begin = int(qBound(0.0, std::floor(left) - 1.0, double(mvals.size())));
            const int end = int(qBound(0.0, std::ceil(right) + 2.0, double(mvals.size())));
            if (begin < end) {
                drawSeriesTrace(p, pr, mvals, begin, end, left, span,
                                effectiveVerticalScale(WaveformModel::kMathChannelIndex),
                                effectiveVerticalOffset(WaveformModel::kMathChannelIndex),
                                mc.color, overview);
            }
        }
    }

    // 2) REF 1 / REF 2
    for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
        const auto &ref = m_model->refWaveform(slot);
        if (!referenceTraceVisible(slot) || ref.values.size() < 2 || ref.sampleRate <= 0.0) continue;
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, overview);
        const double span = winSpanMs * ref.sampleRate / 1000.0;
        const double right = ref.triggerPointExact + winEndMs * ref.sampleRate / 1000.0;
        const double left = right - span;
        const int begin = int(qBound(0.0, std::floor(left) - 1.0, double(ref.values.size())));
        const int end = int(qBound(0.0, std::ceil(right) + 2.0, double(ref.values.size())));
        if (begin < end) {
            const int ch = WaveformModel::kMathChannelIndex + 1 + slot;
            drawSeriesTrace(p, pr, ref.values, begin, end, left, span,
                            effectiveVerticalScale(ch), effectiveVerticalOffset(ch), ref.color, overview);
        }
    }

    if (!overview && m_serialCfg.enabled && m_serialCfg.differential && m_serialCfg.showDiffTrace)
        drawSerialDiffTrace(p, pr);
}

QRect WaveformWidget::xyPlotSquare(const QRect &r) const
{
    const int side = qMax(16, qMin(r.width(), r.height()));
    return QRect(r.center().x() - side / 2, r.center().y() - side / 2, side, side);
}

void WaveformWidget::drawXyPlot(QPainter &p, const QRect &r)
{
    const QRect sq = xyPlotSquare(r);
    if (!m_model) {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, false);
        p.setPen(QPen(QColor(0x1E, 0x2C, 0x40), 0));
        for (int i = 0; i <= 8; ++i) {
            const int x = sq.left() + i * sq.width() / 8;
            const int y = sq.top() + i * sq.height() / 8;
            p.drawLine(x, sq.top(), x, sq.bottom());
            p.drawLine(sq.left(), y, sq.right(), y);
        }
        p.setPen(QPen(QColor(0x3B, 0x55, 0x75), 0));
        p.drawLine(sq.left(), sq.center().y(), sq.right(), sq.center().y());
        p.drawLine(sq.center().x(), sq.top(), sq.center().x(), sq.bottom());
        p.restore();
        return;
    }

    const double scaleX = effectiveVerticalScale(m_xyChX);
    const double scaleY = effectiveVerticalScale(m_xyChY);
    const double offX = effectiveVerticalOffset(m_xyChX);
    const double offY = effectiveVerticalOffset(m_xyChY);
    const QColor colorY = m_model->channelInfo(m_xyChY).color;
    const qreal dpr = devicePixelRatioF();
    const quint64 dataVer = m_model->dataVersion();

    const bool cacheHit = m_xyCacheKey.valid &&
        m_xyCacheKey.dataVersion == dataVer &&
        m_xyCacheKey.recordWindowSeq == m_recordWindowSeq &&
        m_xyCacheKey.chX == m_xyChX &&
        m_xyCacheKey.chY == m_xyChY &&
        m_xyCacheKey.colorY == colorY.rgb() &&
        m_xyCacheKey.sqSize == sq.size() &&
        m_xyCacheKey.recordReplay == m_recordReplay &&
        qFuzzyCompare(1.0 + m_xyCacheKey.dpr, 1.0 + dpr) &&
        qFuzzyCompare(1.0 + m_xyCacheKey.scaleX, 1.0 + scaleX) &&
        qFuzzyCompare(1.0 + m_xyCacheKey.scaleY, 1.0 + scaleY) &&
        qFuzzyCompare(1.0 + m_xyCacheKey.offX, 1.0 + offX) &&
        qFuzzyCompare(1.0 + m_xyCacheKey.offY, 1.0 + offY) &&
        (!m_recordReplay || (qFuzzyCompare(1.0 + m_xyCacheKey.timeScaleMs, 1.0 + m_timeScaleMs) &&
                             qFuzzyCompare(1.0 + m_xyCacheKey.timeOffsetMs, 1.0 + m_timeOffsetMs))) &&
        !m_xyCache.isNull();

    if (cacheHit) {
        p.drawPixmap(sq.topLeft(), m_xyCache);
        return;
    }

    const QSize targetSize(qMax(1, qRound(sq.width() * dpr)),
                           qMax(1, qRound(sq.height() * dpr)));
    if (m_xyCache.size() != targetSize)
        m_xyCache = QPixmap(targetSize);
    m_xyCache.setDevicePixelRatio(dpr);
    m_xyCache.fill(QColor(0x08, 0x0C, 0x14));

    QPainter xp(&m_xyCache);
    xp.setFont(p.font());
    xp.setRenderHint(QPainter::Antialiasing, false);
    const QRect lsq(0, 0, sq.width(), sq.height());

    xp.setPen(QPen(QColor(0x1E, 0x2C, 0x40), 0));
    for (int i = 0; i <= 8; ++i) {
        const int x = i * lsq.width() / 8;
        const int y = i * lsq.height() / 8;
        xp.drawLine(x, 0, x, lsq.bottom());
        xp.drawLine(0, y, lsq.right(), y);
    }
    xp.setPen(QPen(QColor(0x3B, 0x55, 0x75), 0));
    xp.drawLine(0, lsq.center().y(), lsq.right(), lsq.center().y());
    xp.drawLine(lsq.center().x(), 0, lsq.center().x(), lsq.bottom());

    const double pixPerDivX = lsq.width() / 8.0;
    const double pixPerDivY = lsq.height() / 8.0;
    const double cx = lsq.center().x();
    const double cy = lsq.center().y();

    bool drewFastRaw = false;
    if (!m_recordReplay && m_xyChX >= 0 && m_xyChX < m_model->numChannels() &&
        m_xyChY >= 0 && m_xyChY < m_model->numChannels() &&
        m_model->acqProcessMode() == AcqProcessMode::Sample) {
        const ChannelData &cdX = m_model->channelInfo(m_xyChX);
        const ChannelData &cdY = m_model->channelInfo(m_xyChY);
        const auto cpX = cdX.conditionParams(cdX.hwAcCoupled);
        const auto cpY = cdY.conditionParams(cdY.hwAcCoupled);
        const bool simpleX = (cpX.bwLimitHz == 0 && !(cpX.coupling == CouplingMode::AC && !cpX.hardwareAcApplied) &&
                              cdX.processedSamples.isEmpty() && !cdX.samples.isEmpty());
        const bool simpleY = (cpY.bwLimitHz == 0 && !(cpY.coupling == CouplingMode::AC && !cpY.hardwareAcApplied) &&
                              cdY.processedSamples.isEmpty() && !cdY.samples.isEmpty());
        if (simpleX && simpleY) {
            const int nAvail = qMin(cdX.samples.size(), cdY.samples.size());
            const int n = qMin(nAvail, 16384);
            if (n >= 2) {
                const qint16 *pxRaw = cdX.samples.constData() + (cdX.samples.size() - n);
                const qint16 *pyRaw = cdY.samples.constData() + (cdY.samples.size() - n);
                const bool gndX = (cpX.coupling == CouplingMode::GND);
                const bool gndY = (cpY.coupling == CouplingMode::GND);
                const double kx = gndX ? 0.0 : (ScopeDsp::effectiveScale(cpX) * pixPerDivX / scaleX);
                const double bx = cx + ((gndX ? 0.0 : cpX.offsetV) + offX) * pixPerDivX / scaleX;
                const double ky = gndY ? 0.0 : (ScopeDsp::effectiveScale(cpY) * pixPerDivY / scaleY);
                const double by = cy - ((gndY ? 0.0 : cpY.offsetV) + offY) * pixPerDivY / scaleY;

                const int step = qMax(1, n / 8192);
                m_xyPointsScratch.clear();
                m_xyPointsScratch.reserve(n / step + 1);
                for (int i = 0; i < n; i += step) {
                    const int px = qRound(bx + double(pxRaw[i]) * kx);
                    const int py = qRound(by - double(pyRaw[i]) * ky);
                    m_xyPointsScratch.append(QPoint(px, py));
                }
                QPen xyPen(colorY, 0);
                xyPen.setCosmetic(true);
                xp.setPen(xyPen);
                xp.drawPolyline(m_xyPointsScratch.constData(), m_xyPointsScratch.size());
                drewFastRaw = true;
            }
        }
    }

    bool showBucketMsg = false;
    if (!drewFastRaw) {
        bool bucketedX = false;
        bool bucketedY = false;
        const QVector<double> vx = m_recordReplay
            ? visibleRecordPhysicalSamples(m_xyChX, 16384, nullptr, &bucketedX)
            : m_model->recentPhysicalSamples(m_xyChX, 16384);
        const QVector<double> vy = m_recordReplay
            ? visibleRecordPhysicalSamples(m_xyChY, 16384, nullptr, &bucketedY)
            : m_model->recentPhysicalSamples(m_xyChY, 16384);
        if (m_recordReplay && (bucketedX || bucketedY)) {
            showBucketMsg = true;
            xp.setPen(QColor("#F6BF72"));
            xp.drawText(lsq, Qt::AlignCenter | Qt::TextWordWrap,
                        QStringLiteral("当前为全景概览桶数据，请放大视窗后查看原始样点 XY 图"));
        } else {
            const int n = qMin(vx.size(), vy.size());
            if (n >= 2) {
                const double *vxPtr = vx.constData();
                const double *vyPtr = vy.constData();
                const double kx = pixPerDivX / scaleX;
                const double ky = pixPerDivY / scaleY;
                const int step = qMax(1, n / 8192);
                m_xyPointsScratch.clear();
                m_xyPointsScratch.reserve(n / step + 1);
                for (int i = 0; i < n; i += step) {
                    const int px = qRound(cx + (vxPtr[i] + offX) * kx);
                    const int py = qRound(cy - (vyPtr[i] + offY) * ky);
                    m_xyPointsScratch.append(QPoint(px, py));
                }
                QPen xyPen(colorY, 0);
                xyPen.setCosmetic(true);
                xp.setPen(xyPen);
                xp.drawPolyline(m_xyPointsScratch.constData(), m_xyPointsScratch.size());
            }
        }
    }

    if (!showBucketMsg) {
        xp.setPen(QColor("#A5B2C5"));
        xp.drawText(lsq.adjusted(4, 2, -4, -2), Qt::AlignLeft | Qt::AlignBottom,
                    QStringLiteral("X: CH%1 (%2/div)").arg(m_xyChX).arg(scaleX, 0, 'g', 3));
        xp.drawText(lsq.adjusted(4, 2, -4, -2), Qt::AlignLeft | Qt::AlignTop,
                    QStringLiteral("Y: CH%1 (%2/div)").arg(m_xyChY).arg(scaleY, 0, 'g', 3));
    }
    xp.end();

    m_xyCacheKey.valid = true;
    m_xyCacheKey.dataVersion = dataVer;
    m_xyCacheKey.recordWindowSeq = m_recordWindowSeq;
    m_xyCacheKey.chX = m_xyChX;
    m_xyCacheKey.chY = m_xyChY;
    m_xyCacheKey.scaleX = scaleX;
    m_xyCacheKey.scaleY = scaleY;
    m_xyCacheKey.offX = offX;
    m_xyCacheKey.offY = offY;
    m_xyCacheKey.colorY = colorY.rgb();
    m_xyCacheKey.sqSize = sq.size();
    m_xyCacheKey.dpr = dpr;
    m_xyCacheKey.recordReplay = m_recordReplay;
    m_xyCacheKey.timeScaleMs = m_timeScaleMs;
    m_xyCacheKey.timeOffsetMs = m_timeOffsetMs;

    p.drawPixmap(sq.topLeft(), m_xyCache);
}

void WaveformWidget::drawRecordChannel(QPainter &p, const QRect &pr, int ch, bool overview)
{
    if (!m_replayRecord || !m_model || ch < 0 || ch >= m_model->numChannels()) return;
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, overview);
    const double fullEndMs = visibleEndMs();
    const double effOffset = m_timeOffsetMs + (fullEndMs - winEndMs);

    const double spanPoints = winSpanMs * m_recordSampleRate / 1000.0;
    if (spanPoints <= 0.0 || pr.width() <= 1 || pr.height() <= 0) return;
    const double endPoint = (m_recordDurationMs - effOffset) * m_recordSampleRate / 1000.0;
    const double firstPoint = endPoint - spanPoints;
    const double pixelsPerPoint = (pr.width() - 1) / spanPoints;
    const auto &channel = m_model->channel(ch);
    const auto &info = m_replayRecord->info;
    const double gain = (channel.probe > 0 ? channel.probe : 1.0) * (channel.inverted ? -1.0 : 1.0);
    const double adcScale = info.channelScaleVPerLsb(ch) * gain;
    const double adcOffset = info.channelOffsetV(ch) * gain;
    const double vdiv = effectiveVerticalScale(ch);
    const double voff = effectiveVerticalOffset(ch);
    const double voltToPix = pr.height() / (8.0 * vdiv);
    const int yCenter = pr.center().y();
    const int yClampMin = pr.top() - 1;
    const int yClampMax = pr.bottom() + 1;
    const int plotW = pr.width();
    const bool grounded = (channel.coupling == CouplingMode::GND);

    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QPen tracePen(channel.color, 0);
    tracePen.setCosmetic(true);
    tracePen.setCapStyle(Qt::SquareCap);
    p.setPen(tracePen);
    p.setBrush(Qt::NoBrush);

    bool accumActive = false;
    bool hasLeft = false, hasRight = false;
    int leftCol = 0, leftTop = 0, leftBot = 0;
    int rightCol = 0, rightTop = 0, rightBot = 0;
    quint64 previousEnd = 0;
    bool hasPrevious = false;
    QPoint previous;

    auto flushAccum = [&]() {
        if (!accumActive) return;
        flushPixelColumns(p, pr, hasLeft, leftCol, leftTop, leftBot,
                          hasRight, rightCol, rightTop, rightBot);
        accumActive = false;
        hasLeft = hasRight = false;
    };

    auto startOrKeepAccum = [&](quint64 spanDrawnFirst) {
        if (accumActive && previousEnd != spanDrawnFirst)
            flushAccum();
        if (!accumActive) {
            resetPixelColumnBuffer(plotW);
            hasLeft = hasRight = false;
            accumActive = true;
            if (hasPrevious && previousEnd == spanDrawnFirst) {
                const int prevC = previous.x() - pr.left();
                const int prevY = previous.y();
                appendPixelColumnSample(prevC, prevY, prevY, plotW,
                                        hasLeft, leftCol, leftTop, leftBot,
                                        hasRight, rightCol, rightTop, rightBot);
            }
        }
    };

    const auto &activeRecWin = effectiveRecordWindowForRange(overview, firstPoint, endPoint);
    for (const auto &span : activeRecWin.spans) {
        if (ch >= span.channels.size()) continue;
        const auto &samples = span.channels.at(ch);
        if (samples.isEmpty()) continue;

        if (span.bucketPoints <= 1u) {
            const int begin = int(qBound(0.0, std::floor(firstPoint - double(span.firstPoint)), double(samples.size())));
            const int end = int(qBound(0.0, std::ceil(endPoint - double(span.firstPoint)), double(samples.size())));
            if (begin >= end) continue;
            const quint64 spanDrawnFirst = span.firstPoint + quint64(begin);
            const quint64 spanDrawnEnd = span.firstPoint + quint64(end);
            const qint16 *sPtr = samples.constData();

            if (!overview && m_traceRenderMode == TraceRenderMode::Dots && spanPoints <= plotW * 2) {
                flushAccum();
                for (int i = begin; i < end; ++i) {
                    const double x = pr.left() + (double(span.firstPoint) + i - firstPoint) * pixelsPerPoint;
                    const double voltage = grounded ? 0.0 : sPtr[i] * adcScale + adcOffset;
                    const double y = yCenter - (voltage + voff) * voltToPix;
                    p.fillRect(QRectF(x - 1.5, y - 1.5, 3.0, 3.0), channel.color);
                }
                hasPrevious = false;
                continue;
            }

            if (spanPoints > plotW * 2 && pixelsPerPoint > 0.0) {
                startOrKeepAccum(spanDrawnFirst);
                int lastCol = 0, lastY = yCenter;
                const double invScale = 1.0 / pixelsPerPoint;
                const double spanFirst = double(span.firstPoint);
                const double yPerCode = grounded ? 0.0 : (adcScale * voltToPix);
                const double yBase = grounded
                    ? (yCenter - voff * voltToPix)
                    : (yCenter - (adcOffset + voff) * voltToPix);
                int i = begin;
                while (i < end) {
                    const int col = int(std::floor((spanFirst + i - firstPoint) * pixelsPerPoint + 0.5));
                    const double nextEdge = (firstPoint - spanFirst) + (double(col) + 0.5) * invScale;
                    const int iEnd = qBound(i + 1, int(std::ceil(nextEdge)), end);
                    qint16 sMin = 0, sMax = 0;
                    ScopeSimd::minMaxI16(sPtr + i, iEnd - i, sMin, sMax);
                    const int yA = qBound(yClampMin, qRound(yBase - double(sMin) * yPerCode), yClampMax);
                    const int yB = qBound(yClampMin, qRound(yBase - double(sMax) * yPerCode), yClampMax);
                    appendPixelColumnSample(col, qMin(yA, yB), qMax(yA, yB), plotW,
                                            hasLeft, leftCol, leftTop, leftBot,
                                            hasRight, rightCol, rightTop, rightBot);
                    lastCol = col;
                    lastY = qMax(yA, yB);
                    i = iEnd;
                }
                previous = QPoint(pr.left() + lastCol, lastY);
                previousEnd = spanDrawnEnd;
                hasPrevious = true;
                continue;
            }

            flushAccum();
            QPolygon iTrace;
            iTrace.reserve(end - begin);
            for (int i = begin; i < end; ++i) {
                const int x = qRound(pr.left() + (double(span.firstPoint) + i - firstPoint) * pixelsPerPoint);
                const double voltage = grounded ? 0.0 : sPtr[i] * adcScale + adcOffset;
                const int y = qBound(yClampMin, qRound(yCenter - (voltage + voff) * voltToPix), yClampMax);
                iTrace << QPoint(x, y);
            }
            if (iTrace.isEmpty()) continue;
            if (hasPrevious && previousEnd == spanDrawnFirst)
                p.drawLine(previous, iTrace.first());
            if (iTrace.size() == 1) p.drawPoint(iTrace.first());
            else p.drawPolyline(iTrace);
            previous = iTrace.last();
            previousEnd = spanDrawnEnd;
            hasPrevious = true;
            continue;
        }

        const int totalBuckets = samples.size() / 2;
        const double bPts = double(span.bucketPoints);
        const int beginB = int(qBound(0.0, std::floor((firstPoint - double(span.firstPoint)) / bPts) - 1.0,
                                      double(totalBuckets)));
        const int endB = int(qBound(0.0, std::ceil((endPoint - double(span.firstPoint)) / bPts) + 1.0,
                                    double(totalBuckets)));
        if (beginB >= endB) continue;
        const quint64 spanDrawnFirst = span.firstPoint + quint64(beginB) * span.bucketPoints;
        const quint64 spanDrawnEnd = qMin(span.firstPoint + span.pointCount,
                                          span.firstPoint + quint64(endB) * span.bucketPoints);
        const qint16 *sPtr = samples.constData();
        const double pixelsPerBucket = bPts * pixelsPerPoint;

        if (pixelsPerBucket <= 1.0) {
            startOrKeepAccum(spanDrawnFirst);
            int lastCol = 0, lastY = yCenter;
            for (int b = beginB; b < endB; ++b) {
                const double bStart = double(b) * bPts;
                const double bEnd = qMin(double(span.pointCount), double(b + 1) * bPts);
                const int col = qRound((double(span.firstPoint) + 0.5 * (bStart + bEnd) - firstPoint) * pixelsPerPoint);
                const qint16 sMin = sPtr[b * 2];
                const qint16 sMax = sPtr[b * 2 + 1];
                const double vMin = grounded ? 0.0 : sMin * adcScale + adcOffset;
                const double vMax = grounded ? 0.0 : sMax * adcScale + adcOffset;
                const int yA = qBound(yClampMin, qRound(yCenter - (vMin + voff) * voltToPix), yClampMax);
                const int yB = qBound(yClampMin, qRound(yCenter - (vMax + voff) * voltToPix), yClampMax);
                const int yTop = qMin(yA, yB);
                const int yBot = qMax(yA, yB);
                appendPixelColumnSample(col, yTop, yBot, plotW,
                                        hasLeft, leftCol, leftTop, leftBot,
                                        hasRight, rightCol, rightTop, rightBot);
                lastCol = col;
                lastY = yB;
            }
            previous = QPoint(pr.left() + lastCol, lastY);
            previousEnd = spanDrawnEnd;
            hasPrevious = true;
            continue;
        }

        flushAccum();
        QPolygon iTrace;
        iTrace.reserve((endB - beginB) * 2);
        for (int b = beginB; b < endB; ++b) {
            const double bStart = double(b) * bPts;
            const double bEnd = qMin(double(span.pointCount), double(b + 1) * bPts);
            const int x = qRound(pr.left() + (double(span.firstPoint) + 0.5 * (bStart + bEnd) - firstPoint) * pixelsPerPoint);
            const qint16 sMin = sPtr[b * 2];
            const qint16 sMax = sPtr[b * 2 + 1];
            const double vMin = grounded ? 0.0 : sMin * adcScale + adcOffset;
            const double vMax = grounded ? 0.0 : sMax * adcScale + adcOffset;
            const int yMin = qBound(yClampMin, qRound(yCenter - (vMin + voff) * voltToPix), yClampMax);
            const int yMax = qBound(yClampMin, qRound(yCenter - (vMax + voff) * voltToPix), yClampMax);
            iTrace << QPoint(x, yMin);
            if (yMax != yMin)
                iTrace << QPoint(x, yMax);
        }
        if (iTrace.isEmpty()) continue;
        if (hasPrevious && previousEnd == spanDrawnFirst)
            p.drawLine(previous, iTrace.first());
        if (iTrace.size() == 1) p.drawPoint(iTrace.first());
        else p.drawPolyline(iTrace);
        previous = iTrace.last();
        previousEnd = spanDrawnEnd;
        hasPrevious = true;
    }

    flushAccum();
    p.restore();
}

const CursorGroup &WaveformWidget::activeCursorGroup() const
{
    static const CursorGroup fallback;
    if (m_cursorState.groups.isEmpty()) return fallback;
    const int idx = qBound(0, m_cursorState.activeGroup, m_cursorState.groups.size() - 1);
    return m_cursorState.groups.at(idx);
}

CursorGroup &WaveformWidget::activeCursorGroupMutable()
{
    m_cursorState.normalize();
    return m_cursorState.groups[m_cursorState.activeGroup];
}

QString WaveformWidget::sourceUnit(int src) const
{
    if (!m_model) return QStringLiteral("V");
    if (src >= 0 && src < m_model->numChannels())
        return m_model->channelInfo(src).unit;
    if (src == WaveformModel::kMathChannelIndex) {
        QString u;
        cachedMathSeries(nullptr, &u);
        return u.trimmed().isEmpty() ? QStringLiteral("V") : u;
    }
    const int refIdx = src - (WaveformModel::kMathChannelIndex + 1);
    if (refIdx >= 0 && refIdx < WaveformModel::kRefCount && m_model->refWaveform(refIdx).valid) {
        const QString u = m_model->refWaveform(refIdx).unit;
        return u.trimmed().isEmpty() ? QStringLiteral("V") : u;
    }
    return QStringLiteral("V");
}

QColor WaveformWidget::sourceColor(int src) const
{
    if (!m_model) return QColor(0xE0, 0xE8, 0xF0);
    if (src >= 0 && src < m_model->numChannels())
        return m_model->channelInfo(src).color;
    if (src == WaveformModel::kMathChannelIndex)
        return m_model->mathConfig().color;
    const int refIdx = src - (WaveformModel::kMathChannelIndex + 1);
    if (refIdx >= 0 && refIdx < WaveformModel::kRefCount)
        return m_model->refWaveform(refIdx).color;
    return QColor(0xE0, 0xE8, 0xF0);
}

const QVector<double> &WaveformWidget::cachedMathSeries(double *outRate, QString *outUnit) const
{
    if (!m_model || m_recordReplay || !m_model->mathConfig().enabled) {
        m_mathSeriesCache.values.clear();
        m_mathSeriesCache.enabled = false;
        m_mathSeriesCache.sampleRate = 0.0;
        m_mathSeriesCache.unit = QStringLiteral("V");
        if (outRate) *outRate = 0.0;
        if (outUnit) *outUnit = QStringLiteral("V");
        return m_mathSeriesCache.values;
    }
    const auto &mc = m_model->mathConfig();
    const quint64 ver = m_model->dataVersion();
    const int acq = int(m_model->acqProcessMode());
    const int avg = m_model->averageCount();
    const bool hit = (m_mathSeriesCache.enabled == mc.enabled) &&
                     (m_mathSeriesCache.dataVersion == ver) &&
                     (m_mathSeriesCache.op == int(mc.op)) &&
                     (m_mathSeriesCache.srcA == mc.srcA) &&
                     (m_mathSeriesCache.srcB == mc.srcB) &&
                     qFuzzyCompare(1.0 + m_mathSeriesCache.lowPassHz, 1.0 + mc.lowPassHz) &&
                     (m_mathSeriesCache.acqMode == acq) &&
                     (m_mathSeriesCache.avgCount == avg);
    if (!hit) {
        double r = 0.0;
        QString u = QStringLiteral("V");
        m_mathSeriesCache.values = m_model->computeMathSeries(&r, &u);
        m_mathSeriesCache.dataVersion = ver;
        m_mathSeriesCache.enabled = mc.enabled;
        m_mathSeriesCache.op = int(mc.op);
        m_mathSeriesCache.srcA = mc.srcA;
        m_mathSeriesCache.srcB = mc.srcB;
        m_mathSeriesCache.lowPassHz = mc.lowPassHz;
        m_mathSeriesCache.acqMode = acq;
        m_mathSeriesCache.avgCount = avg;
        m_mathSeriesCache.sampleRate = r;
        m_mathSeriesCache.unit = u.trimmed().isEmpty() ? QStringLiteral("V") : u;
    }
    if (outRate) *outRate = m_mathSeriesCache.sampleRate;
    if (outUnit) *outUnit = m_mathSeriesCache.unit;
    return m_mathSeriesCache.values;
}

bool WaveformWidget::sampleValueAtTimeMs(int src, double tMs, double *outVal) const
{
    if (outVal) *outVal = std::numeric_limits<double>::quiet_NaN();
    if (!m_model || !std::isfinite(tMs)) return false;

    auto evalSeries = [&](const QVector<double> &vals, double idxExact) -> bool {
        const int n = vals.size();
        if (n < 1 || !std::isfinite(idxExact)) return false;
        if (idxExact < -0.5 || idxExact > double(n - 1) + 0.5) return false;
        const double clampedIdx = qBound(0.0, idxExact, double(n - 1));
        const int i0 = qBound(0, int(std::floor(clampedIdx)), n - 1);
        const int i1 = qMin(i0 + 1, n - 1);
        const double frac = qBound(0.0, clampedIdx - double(i0), 1.0);
        if (outVal) *outVal = vals.at(i0) * (1.0 - frac) + vals.at(i1) * frac;
        return true;
    };

    // 1) REF1 / REF2
    const int refIdx = src - (WaveformModel::kMathChannelIndex + 1);
    if (refIdx >= 0 && refIdx < WaveformModel::kRefCount) {
        if (m_recordReplay) return false;
        const auto &ref = m_model->refWaveform(refIdx);
        if (!ref.valid || ref.values.isEmpty() || ref.sampleRate <= 0.0) return false;
        const double idxExact = ref.triggerPointExact + tMs * ref.sampleRate / 1000.0;
        return evalSeries(ref.values, idxExact);
    }

    // 2) Math M1
    if (src == WaveformModel::kMathChannelIndex) {
        if (m_recordReplay) return false;
        double rate = 0.0;
        const QVector<double> &mvals = cachedMathSeries(&rate);
        if (mvals.isEmpty() || rate <= 0.0) return false;
        const auto &completed = m_model->completedCapture();
        const double idxExact = completed.received
            ? (completed.triggerPointExact + tMs * rate / 1000.0)
            : (double(mvals.size() - 1) - (m_model->captureEndMs() - tMs) * rate / 1000.0);
        return evalSeries(mvals, idxExact);
    }

    if (src < 0 || src >= m_model->numChannels()) return false;
    const auto &channel = m_model->channel(src);

    // 3) SMB 长记录回放
    if (m_recordReplay) {
        if (!m_replayRecord || m_recordSampleRate == 0) return false;
        const double targetPt = (tMs + m_recordTriggerMs) * double(m_recordSampleRate) / 1000.0;
        if (targetPt < -0.5 || targetPt > double(m_recordPoints) - 0.5) return false;
        const double clampedPt = qBound(0.0, targetPt, double(qMax<quint64>(1, m_recordPoints) - 1));
        const auto &info = m_replayRecord->info;
        const double gain = (channel.probe > 0 ? channel.probe : 1.0) * (channel.inverted ? -1.0 : 1.0);
        const double adcScale = info.channelScaleVPerLsb(src) * gain;
        const double adcOffset = info.channelOffsetV(src) * gain;
        auto trySampleFromWindow = [&](const SmbReplayWindow &win) -> bool {
            for (const auto &span : win.spans) {
                if (src >= span.channels.size()) continue;
                const auto &samples = span.channels.at(src);
                if (samples.isEmpty()) continue;
                if (clampedPt < double(span.firstPoint) || clampedPt >= double(span.firstPoint + span.pointCount))
                    continue;
                if (outVal) {
                    if (channel.coupling == CouplingMode::GND) {
                        *outVal = 0.0;
                    } else if (span.bucketPoints <= 1u) {
                        const int i0 = qBound(0, int(std::floor(clampedPt - double(span.firstPoint))), samples.size() - 1);
                        const int i1 = qMin(i0 + 1, samples.size() - 1);
                        const double frac = qBound(0.0, (clampedPt - double(span.firstPoint)) - double(i0), 1.0);
                        *outVal = (double(samples.at(i0)) * (1.0 - frac) + double(samples.at(i1)) * frac) * adcScale + adcOffset;
                    } else {
                        const int totalBuckets = samples.size() / 2;
                        if (totalBuckets <= 0) return false;
                        const int b = qBound(0, int(std::floor((clampedPt - double(span.firstPoint)) / double(span.bucketPoints))),
                                             totalBuckets - 1);
                        *outVal = 0.5 * (double(samples.at(b * 2)) + double(samples.at(b * 2 + 1))) * adcScale + adcOffset;
                    }
                }
                return true;
            }
            return false;
        };
        if (m_zoomEnabled && !m_recordZoomWindow.spans.isEmpty() && trySampleFromWindow(m_recordZoomWindow))
            return true;
        return trySampleFromWindow(m_recordWindow);
    }

    // 4) 定长采集进行中预览 (capturePreview)
    const auto &preview = m_model->capturePreview();
    if (preview.received && preview.sampleRate > 0) {
        if (!(preview.mask & (1u << src))) return false;
        const double idxExact = double(preview.triggerPoint) + tMs * double(preview.sampleRate) / 1000.0;
        if (idxExact < -0.5 || idxExact > double(preview.received - 1) + 0.5) return false;
        if (channel.coupling == CouplingMode::GND) {
            if (outVal) *outVal = 0.0;
            return true;
        }
        const double adcScale = VoltageConverter::makeK(
            VoltageConverter::nominalRangeForCode(preview.channels.range_code[src]),
            channel.probe, preview.cardRange) * (channel.inverted ? -1.0 : 1.0);
        const int i0 = qBound(0, int(std::floor(qBound(0.0, idxExact, double(preview.received - 1)))),
                              qMax(0, preview.received - 1));
        const int i1 = qMin(i0 + 1, qMax(0, preview.received - 1));
        const double frac = qBound(0.0, idxExact - double(i0), 1.0);
        if (channel.ring && channel.ring->available() >= quint32(i1 + 1)) {
            qint16 pair[2] = {0, 0};
            const quint32 count = quint32(i1 - i0 + 1);
            const quint64 backOff = quint64(channel.ring->available()) - quint64(i1 + 1);
            if (channel.ring->readWindowBack(pair, count, backOff) == count) {
                const double s = (count == 2)
                    ? (double(pair[0]) * (1.0 - frac) + double(pair[1]) * frac)
                    : double(pair[0]);
                if (outVal) *outVal = s * adcScale + channel.offsetV;
                return true;
            }
        }
        const auto &peaks = preview.peaks[src];
        const int blk = i0 / CapturePreview::blockPoints;
        if (blk >= 0 && blk < peaks.size()) {
            const auto &pk = peaks.at(blk);
            if (outVal) *outVal = 0.5 * (double(pk.minimum) + double(pk.maximum)) * adcScale + channel.offsetV;
            return true;
        }
        return false;
    }

    // 5) 定长完成缓存 (completedCapture)
    const auto &completed = m_model->completedCapture();
    if (completed.received && completed.sampleRate > 0) {
        if (!(completed.mask & (1u << src))) return false;
        const double idxExact = completed.triggerPointExact + tMs * double(completed.sampleRate) / 1000.0;
        if (!channel.processedSamples.isEmpty())
            return evalSeries(channel.processedSamples, idxExact);
        if (channel.samples.isEmpty()) return false;
        const int n = qMin(completed.points, channel.samples.size());
        if (n < 1 || idxExact < -0.5 || idxExact > double(n - 1) + 0.5) return false;
        const double clamped = qBound(0.0, idxExact, double(n - 1));
        const int i0 = qBound(0, int(std::floor(clamped)), n - 1);
        const int i1 = qMin(i0 + 1, n - 1);
        const double frac = qBound(0.0, clamped - double(i0), 1.0);
        ChannelConditionParams cparams = channel.conditionParams(
            (completed.hwAcMask & (1u << src)) != 0, completed.sampleRate);
        cparams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[src]);
        cparams.cardRange = completed.cardRange;
        if (cparams.coupling == CouplingMode::GND) {
            if (outVal) *outVal = 0.0;
            return true;
        }
        if (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) {
            QVector<double> localPhys;
            int localOff = 0;
            conditionLocalSlice(channel.samples.constData(), n, i0, i1 + 1,
                                cparams, m_model->acqProcessMode(),
                                completed.hasMeanCode[src], completed.meanCode[src],
                                localPhys, localOff);
            return evalSeries(localPhys, clamped - double(localOff));
        }
        if (outVal) {
            const double k = ScopeDsp::effectiveScale(cparams);
            const double sInterp = double(channel.samples.at(i0)) * (1.0 - frac) + double(channel.samples.at(i1)) * frac;
            if (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied) {
                const double mean = completed.hasMeanCode[src] ? completed.meanCode[src] : 0.0;
                *outVal = (sInterp - mean) * k;
            } else {
                *outVal = sInterp * k + channel.offsetV;
            }
        }
        return true;
    }

    // 6) 离线单文件 (CSV / BIN / RAW / 单段) — 与 drawChannel 共用同一 m_offlineCondCache 键
    if (channel.offlineData) {
        if (channel.samples.isEmpty() || channel.sampleRate <= 0.0) return false;
        const int n = channel.samples.size();
        const double idxExact = double(n - 1) - (m_model->captureEndMs() - tMs) * channel.sampleRate / 1000.0;
        if (idxExact < -0.5 || idxExact > double(n - 1) + 0.5) return false;
        const auto &entry = ensureOfflineCondCache(src, channel);
        if (entry.isFullPhys)
            return evalSeries(entry.phys, idxExact);
        const ChannelConditionParams cparams = channel.conditionParams(channel.hwAcCoupled);
        if (cparams.coupling == CouplingMode::GND) {
            if (outVal) *outVal = 0.0;
            return true;
        }
        const double clamped = qBound(0.0, idxExact, double(n - 1));
        const int i0 = qBound(0, int(std::floor(clamped)), n - 1);
        const int i1 = qMin(i0 + 1, n - 1);
        const AcqProcessMode acqMode = m_model ? m_model->acqProcessMode() : AcqProcessMode::Sample;
        if ((cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) || acqMode == AcqProcessMode::HiRes) {
            QVector<double> localPhys;
            int localOff = 0;
            conditionLocalSlice(channel.samples.constData(), n, i0, i1 + 1,
                                cparams, acqMode, entry.hasMeanCode, entry.meanCode,
                                localPhys, localOff);
            return evalSeries(localPhys, clamped - double(localOff));
        }
        if (outVal) {
            const double frac = qBound(0.0, clamped - double(i0), 1.0);
            const double k = ScopeDsp::effectiveScale(cparams);
            const double sInterp = double(channel.samples.at(i0)) * (1.0 - frac) + double(channel.samples.at(i1)) * frac;
            if (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied)
                *outVal = (sInterp - entry.meanCode) * k;
            else
                *outVal = sInterp * k + cparams.offsetV;
        }
        return true;
    }

    // 7) 实时连续流 (indexed 或普通 ring，O(1) 局部切片)
    if (!channel.ring || channel.sampleRate <= 0.0) return false;
    const auto &ring = *channel.ring;
    if (ring.indexed()) {
        const quint64 firstP = ring.firstPoint();
        const quint64 endP = ring.endPoint();
        if (endP <= firstP) return false;
        const double targetPt = tMs * channel.sampleRate / 1000.0;
        if (targetPt < double(firstP) - 0.5 || targetPt > double(endP - 1) + 0.5) return false;
        const double clampedPt = qBound(double(firstP), targetPt, double(endP - 1));
        const quint64 p0 = quint64(std::floor(clampedPt));
        const quint64 p1 = qMin(p0 + 1, endP - 1);
        ring.pointSpansInto(p0, p1 + 1, m_spanScratch);
        if (m_spanScratch.isEmpty()) return false;
        bool has0 = false, has1 = false;
        qint16 s0 = 0, s1 = 0;
        for (const auto &sp : m_spanScratch) {
            if (!has0 && p0 >= sp.first && p0 < sp.end) {
                s0 = ring.sampleAtStorage(sp.storage + (p0 - sp.first));
                has0 = true;
            }
            if (!has1 && p1 >= sp.first && p1 < sp.end) {
                s1 = ring.sampleAtStorage(sp.storage + (p1 - sp.first));
                has1 = true;
            }
        }
        if (!has0) return false;
        if (!has1) s1 = s0;
        const double frac = qBound(0.0, clampedPt - double(p0), 1.0);
        if (outVal) {
            if (channel.coupling == CouplingMode::GND) *outVal = 0.0;
            else {
                const double scale = ScopeDsp::effectiveScale(channel.conditionParams(channel.hwAcCoupled));
                *outVal = (double(s0) * (1.0 - frac) + double(s1) * frac) * scale + channel.offsetV;
            }
        }
        return true;
    }

    const quint32 avail = ring.available();
    if (avail < 2) return false;
    const double backFloat = (m_model->captureEndMs() - tMs) * channel.sampleRate / 1000.0;
    if (backFloat < -0.5 || backFloat > double(avail - 1) + 0.5) return false;
    const double clampedBack = qBound(0.0, backFloat, double(avail - 1));
    const ChannelConditionParams cparams = channel.conditionParams(channel.hwAcCoupled);
    if (cparams.coupling == CouplingMode::GND) {
        if (outVal) *outVal = 0.0;
        return true;
    }
    const bool softAc = (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied);
    const AcqProcessMode acqMode = m_model->acqProcessMode();
    const bool needFilter = (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) ||
                            (acqMode == AcqProcessMode::HiRes);

    if (!needFilter) {
        const quint32 halfWin = softAc ? 2048u : 2u;
        const quint64 backFloor = quint64(std::floor(clampedBack));
        const quint64 backStart = (backFloor > halfWin) ? (backFloor - halfWin) : 0ULL;
        const quint32 wantCount = qMin<quint32>(halfWin * 2u + 2u, quint32(avail - backStart));
        if (m_sampleScratch.size() < int(wantCount))
            m_sampleScratch.resize(int(wantCount));
        const quint32 got = ring.readWindowBack(m_sampleScratch.data(), wantCount, backStart);
        if (got < 1) return false;
        const qint16 *rawPtr = m_sampleScratch.constData();
        const double localIdx = qBound(0.0, double(got - 1) - (clampedBack - double(backStart)), double(got - 1));
        const int i0 = qBound(0, int(std::floor(localIdx)), int(got) - 1);
        const int i1 = qMin(i0 + 1, int(got) - 1);
        const double frac = qBound(0.0, localIdx - double(i0), 1.0);
        const double sInterp = double(rawPtr[i0]) * (1.0 - frac) + double(rawPtr[i1]) * frac;
        const double scale = ScopeDsp::effectiveScale(cparams);
        if (softAc) {
            qint16 mn = 0, mx = 0;
            qint64 sum = 0;
            ScopeSimd::minMaxSumI16(rawPtr, int(got), mn, mx, sum);
            const double mean = double(sum) / double(got);
            if (outVal) *outVal = (sInterp - mean) * scale;
        } else {
            if (outVal) *outVal = sInterp * scale + cparams.offsetV;
        }
        return true;
    }

    const quint32 halfWin = softAc ? 2048u : (acqMode == AcqProcessMode::HiRes ? 32u : 4u);
    const quint64 backStart = (quint64(std::floor(clampedBack)) > halfWin)
        ? (quint64(std::floor(clampedBack)) - halfWin) : 0ULL;
    const quint32 wantCount = qMin<quint32>(halfWin * 2u + 2u, quint32(avail - backStart));
    if (m_sampleScratch.size() < int(wantCount))
        m_sampleScratch.resize(int(wantCount));
    const quint32 got = ring.readWindowBack(m_sampleScratch.data(), wantCount, backStart);
    if (got < 1) return false;
    QVector<double> phys = ScopeDsp::conditionSamples(
        m_sampleScratch.constData(), int(got), cparams);
    if (acqMode == AcqProcessMode::HiRes && phys.size() >= 8)
        phys = ScopeDsp::applyHiRes(phys, qBound(4, phys.size() / 8, 16));
    const double localIdx = double(phys.size() - 1) - (clampedBack - double(backStart));
    return evalSeries(phys, localIdx);
}

bool WaveformWidget::sampleValueAtX(int ch, int xPixel, const QRect &r, double *outVal, double *outTimeUs) const
{
    if (!m_model || r.width() <= 1) return false;
    const double tMs = xToTimeMs(xPixel, r);
    if (outTimeUs) *outTimeUs = tMs * 1000.0;
    return sampleValueAtTimeMs(ch, tMs, outVal);
}

void WaveformWidget::ensureGroupInitialized(CursorGroup &g, const QRect &r, double xOff) const
{
    if (!r.isValid()) return;
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    if (!g.timeInitialized && winSpanMs > 0.0) {
        const double rxA = qBound(0.05, g.screenRatioXA + xOff, 0.95);
        const double rxB = qBound(0.05, g.screenRatioXB - xOff, 0.95);
        g.timeAMs = winStartMs + rxA * winSpanMs;
        g.timeBMs = winStartMs + rxB * winSpanMs;
        g.screenRatioXA = rxA;
        g.screenRatioXB = rxB;
        g.timeInitialized = true;
    }
    if (!g.voltInitialized) {
        const int srcA = g.sourceA;
        const int srcB = g.effectiveSourceB();
        g.voltA = -effectiveVerticalOffset(srcA) + qBound(-1.0, g.screenRatioYA, 1.0) * 4.0 * effectiveVerticalScale(srcA);
        g.voltB = -effectiveVerticalOffset(srcB) + qBound(-1.0, g.screenRatioYB, 1.0) * 4.0 * effectiveVerticalScale(srcB);
        g.voltInitialized = true;
    }
    if (m_xyEnabled && !g.xyInitialized) {
        const double sX = effectiveVerticalScale(m_xyChX);
        const double oX = effectiveVerticalOffset(m_xyChX);
        const double sY = effectiveVerticalScale(m_xyChY);
        const double oY = effectiveVerticalOffset(m_xyChY);
        g.xyXA = -oX + (g.screenRatioXA - 0.5) * 8.0 * sX;
        g.xyXB = -oX + (g.screenRatioXB - 0.5) * 8.0 * sX;
        g.xyYA = -oY + qBound(-1.0, g.screenRatioYA, 1.0) * 4.0 * sY;
        g.xyYB = -oY + qBound(-1.0, g.screenRatioYB, 1.0) * 4.0 * sY;
        g.xyInitialized = true;
    }
}

void WaveformWidget::ensureAllCursorGroupsInitialized()
{
    m_cursorState.normalize();
    const QRect pr = mainPlotRect();
    if (!pr.isValid()) return;
    for (int i = 0; i < m_cursorState.groups.size(); ++i) {
        CursorGroup &g = m_cursorState.groups[i];
        if (g.mode != CursorOff)
            ensureGroupInitialized(g, pr, i * 0.04);
    }
}

void WaveformWidget::syncCursorsOnViewChange()
{
    m_cursorState.normalize();
    const QRect mainPr = mainPlotRect();
    if (!mainPr.isValid()) return;
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    const QRect sq = xyPlotSquare(mainPr);

    for (int i = 0; i < m_cursorState.groups.size(); ++i) {
        CursorGroup &g = m_cursorState.groups[i];
        if (g.mode == CursorOff) continue;
        ensureGroupInitialized(g, mainPr, i * 0.04);
        if (m_cursorState.anchor == CursorAnchor::Screen) {
            if (m_xyEnabled) {
                g.xyXA = xToXyValue(m_xyChX, sq.left() + g.screenRatioXA * qMax(1, sq.width() - 1), sq);
                g.xyXB = xToXyValue(m_xyChX, sq.left() + g.screenRatioXB * qMax(1, sq.width() - 1), sq);
                g.xyYA = yToXyValue(m_xyChY, sq.center().y() - g.screenRatioYA * sq.height() / 2.0, sq);
                g.xyYB = yToXyValue(m_xyChY, sq.center().y() - g.screenRatioYB * sq.height() / 2.0, sq);
            } else {
                g.timeAMs = winStartMs + g.screenRatioXA * winSpanMs;
                g.timeBMs = winStartMs + g.screenRatioXB * winSpanMs;
                const int srcA = g.sourceA;
                const int srcB = g.effectiveSourceB();
                g.voltA = pixelToVoltageForChannelF(srcA, mainPr.center().y() - g.screenRatioYA * mainPr.height() / 2.0, mainPr);
                g.voltB = pixelToVoltageForChannelF(srcB, mainPr.center().y() - g.screenRatioYB * mainPr.height() / 2.0, mainPr);
            }
        } else {
            // 锁波形模式：保持物理坐标，仅刷新百分比镜像
            if (m_xyEnabled) {
                if (sq.width() > 1 && sq.height() > 1) {
                    g.screenRatioXA = (xyValueToX(m_xyChX, g.xyXA, sq) - sq.left()) / double(sq.width() - 1);
                    g.screenRatioXB = (xyValueToX(m_xyChX, g.xyXB, sq) - sq.left()) / double(sq.width() - 1);
                    g.screenRatioYA = (sq.center().y() - xyValueToY(m_xyChY, g.xyYA, sq)) / (double(sq.height()) / 2.0);
                    g.screenRatioYB = (sq.center().y() - xyValueToY(m_xyChY, g.xyYB, sq)) / (double(sq.height()) / 2.0);
                }
            } else if (winSpanMs > 0.0 && mainPr.height() > 1) {
                g.screenRatioXA = (g.timeAMs - winStartMs) / winSpanMs;
                g.screenRatioXB = (g.timeBMs - winStartMs) / winSpanMs;
                const int srcA = g.sourceA;
                const int srcB = g.effectiveSourceB();
                g.screenRatioYA = (mainPr.center().y() - voltageToYForChannel(srcA, g.voltA, mainPr)) / (double(mainPr.height()) / 2.0);
                g.screenRatioYB = (mainPr.center().y() - voltageToYForChannel(srcB, g.voltB, mainPr)) / (double(mainPr.height()) / 2.0);
            }
        }
        if (g.mode == CursorTrack && !m_xyEnabled) {
            double vA = 0.0, vB = 0.0;
            if (sampleValueAtTimeMs(g.sourceA, g.timeAMs, &vA)) g.voltA = vA;
            if (sampleValueAtTimeMs(g.effectiveSourceB(), g.timeBMs, &vB)) g.voltB = vB;
        }
    }
    notifyActiveCursorLegacySignals(m_cursorState.activeGroup);
}

QList<int> WaveformWidget::availableCursorSources() const
{
    QList<int> list;
    if (!m_model) return {0};
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        const bool vis = (m_channelMask & (1u << ch)) != 0;
        const bool valid = m_recordReplay
            ? (m_replayRecord && (m_replayRecord->info.channelMask & (1u << ch)))
            : (m_model->channelInfo(ch).enabled || m_model->channelInfo(ch).visible ||
               (m_model->completedCapture().received && (m_model->completedCapture().mask & (1u << ch))));
        if (vis && valid)
            list.append(ch);
    }
    if (list.isEmpty()) {
        for (int ch = 0; ch < m_model->numChannels(); ++ch)
            if (m_channelMask & (1u << ch)) list.append(ch);
    }
    if (list.isEmpty()) list.append(0);
    if (!m_recordReplay) {
        if (m_model->mathConfig().enabled)
            list.append(WaveformModel::kMathChannelIndex);
        for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
            if (m_model->refWaveform(slot).valid)
                list.append(WaveformModel::kMathChannelIndex + 1 + slot);
        }
    }
    return list;
}

CursorGroupReadout WaveformWidget::buildGroupReadout(int idx) const
{
    CursorGroupReadout ro;
    if (idx < 0 || idx >= m_cursorState.groups.size()) return ro;
    const CursorGroup &g = m_cursorState.groups.at(idx);
    ro.groupIndex = idx;
    ro.groupId = g.id;
    ro.mode = g.mode;
    ro.xyPlotMode = m_xyEnabled;
    ro.sourceA = m_xyEnabled ? m_xyChX : g.sourceA;
    ro.sourceB = m_xyEnabled ? m_xyChY : g.effectiveSourceB();
    if (!m_cursorOverlayEnabled || !g.enabled || g.mode == CursorOff) return ro;

    if (m_xyEnabled) {
        ro.unitX = sourceUnit(m_xyChX);
        ro.unitY = sourceUnit(m_xyChY);
        ro.xA = g.xyXA;
        ro.xB = g.xyXB;
        ro.yA = g.xyYA;
        ro.yB = g.xyYB;
        ro.validA = true;
        ro.validB = true;
        ro.deltaX = g.xyXB - g.xyXA;
        ro.deltaY = g.xyYB - g.xyYA;
        ro.invDeltaX = (std::fabs(ro.deltaX) > 1e-12) ? (1.0 / ro.deltaX) : std::numeric_limits<double>::quiet_NaN();
        ro.slope = (std::fabs(ro.deltaX) > 1e-12) ? (ro.deltaY / ro.deltaX) : std::numeric_limits<double>::quiet_NaN();
        ro.hasPolar = true;
        ro.rA = std::hypot(ro.xA, ro.yA);
        ro.thetaADeg = qRadiansToDegrees(std::atan2(ro.yA, ro.xA));
        ro.rB = std::hypot(ro.xB, ro.yB);
        ro.thetaBDeg = qRadiansToDegrees(std::atan2(ro.yB, ro.xB));
        ro.deltaR = ro.rB - ro.rA;
        double dTheta = ro.thetaBDeg - ro.thetaADeg;
        while (dTheta > 180.0) dTheta -= 360.0;
        while (dTheta <= -180.0) dTheta += 360.0;
        ro.deltaThetaDeg = dTheta;
        return ro;
    }

    ro.unitX = QStringLiteral("s");
    ro.unitY = sourceUnit(g.sourceA);
    ro.xA = g.timeAMs;
    ro.xB = g.timeBMs;
    const double dtSec = qAbs(ro.xB - ro.xA) / 1000.0;
    ro.deltaX = ro.xB - ro.xA;
    ro.invDeltaX = (dtSec > 1e-12) ? (1.0 / dtSec) : std::numeric_limits<double>::quiet_NaN();

    if (g.mode == CursorTrack) {
        double vA = std::numeric_limits<double>::quiet_NaN();
        double vB = std::numeric_limits<double>::quiet_NaN();
        ro.validA = sampleValueAtTimeMs(g.sourceA, g.timeAMs, &vA);
        ro.validB = sampleValueAtTimeMs(g.effectiveSourceB(), g.timeBMs, &vB);
        ro.yA = ro.validA ? vA : std::numeric_limits<double>::quiet_NaN();
        ro.yB = ro.validB ? vB : std::numeric_limits<double>::quiet_NaN();
        if (ro.validA && ro.validB) {
            ro.deltaY = ro.yB - ro.yA;
            const double signedDtSec = (ro.xB - ro.xA) / 1000.0;
            ro.slope = (std::fabs(signedDtSec) > 1e-12)
                ? (ro.deltaY / signedDtSec) : std::numeric_limits<double>::quiet_NaN();
        } else {
            ro.deltaY = std::numeric_limits<double>::quiet_NaN();
            ro.slope = std::numeric_limits<double>::quiet_NaN();
        }

        if (m_cursorState.trackAllVisible && idx == m_cursorState.activeGroup) {
            for (int s : availableCursorSources()) {
                CursorProbeRow row;
                row.source = s;
                row.label = formatSourceLabel(s);
                row.color = sourceColor(s);
                row.unit = sourceUnit(s);
                double pa = 0.0, pb = 0.0;
                row.validA = sampleValueAtTimeMs(s, g.timeAMs, &pa);
                row.validB = sampleValueAtTimeMs(s, g.timeBMs, &pb);
                if (row.validA) row.valA = pa;
                if (row.validB) row.valB = pb;
                ro.allChannelProbes.append(row);
            }
        }
    } else {
        ro.yA = g.voltA;
        ro.yB = g.voltB;
        ro.validA = true;
        ro.validB = true;
        ro.deltaY = ro.yB - ro.yA;
        const double signedDtSec = (ro.xB - ro.xA) / 1000.0;
        ro.slope = (g.mode == CursorAll && std::fabs(signedDtSec) > 1e-12)
            ? (ro.deltaY / signedDtSec) : std::numeric_limits<double>::quiet_NaN();
    }
    return ro;
}

QVector<CursorGroupReadout> WaveformWidget::cursorReadouts() const
{
    QVector<CursorGroupReadout> out;
    out.reserve(m_cursorState.groups.size());
    for (int i = 0; i < m_cursorState.groups.size(); ++i)
        out.append(buildGroupReadout(i));
    return out;
}

CursorGroupReadout WaveformWidget::activeCursorReadout() const
{
    const int idx = qBound(0, m_cursorState.activeGroup, qMax(0, m_cursorState.groups.size() - 1));
    return buildGroupReadout(idx);
}

QVector<ActiveTimeCursorInfo> WaveformWidget::activeTimeCursors() const
{
    QVector<ActiveTimeCursorInfo> out;
    if (!m_cursorOverlayEnabled || m_xyEnabled) return out;

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    const bool hasAbs = canShowAbsoluteTime();

    auto computeSampleIndex = [&](double tMs, bool &ok) -> quint64 {
        ok = false;
        if (!std::isfinite(tMs)) return 0;
        if (m_recordReplay) {
            if (!m_replayRecord || m_recordSampleRate == 0 || m_recordPoints == 0) return 0;
            const double pt = (tMs + m_recordTriggerMs) * double(m_recordSampleRate) / 1000.0;
            if (pt < -0.5 || pt > double(m_recordPoints) - 0.5) return 0;
            ok = true;
            return quint64(qBound(0.0, std::round(pt), double(m_recordPoints - 1)));
        }
        if (!m_model) return 0;
        const auto &preview = m_model->capturePreview();
        if (preview.received && preview.sampleRate > 0) {
            const double pt = double(preview.triggerPoint) + tMs * double(preview.sampleRate) / 1000.0;
            if (pt < -0.5 || pt > double(preview.received - 1) + 0.5) return 0;
            ok = true;
            return quint64(qBound(0.0, std::round(pt), double(preview.received - 1)));
        }
        const auto &completed = m_model->completedCapture();
        if (completed.received && completed.sampleRate > 0 && completed.points > 0) {
            const double pt = completed.triggerPointExact + tMs * double(completed.sampleRate) / 1000.0;
            if (pt < -0.5 || pt > double(completed.points - 1) + 0.5) return 0;
            ok = true;
            return quint64(qBound(0.0, std::round(pt), double(completed.points - 1)));
        }
        const quint32 mask = m_channelMask;
        const int nch = qMin(m_model->numChannels(), 32);
        for (int ch = 0; ch < nch; ++ch) {
            if (!(mask & (1u << ch))) continue;
            const auto &cd = m_model->channel(ch);
            if (cd.sampleRate <= 0.0) continue;
            if (cd.offlineData && !cd.samples.isEmpty()) {
                const int n = cd.samples.size();
                const double pt = double(n - 1) - (m_model->captureEndMs() - tMs) * cd.sampleRate / 1000.0;
                if (pt < -0.5 || pt > double(n - 1) + 0.5) return 0;
                ok = true;
                return quint64(qBound(0.0, std::round(pt), double(n - 1)));
            }
            if (cd.ring && cd.ring->indexed() && cd.ring->endPoint() > cd.ring->firstPoint()) {
                const double pt = tMs * cd.sampleRate / 1000.0;
                if (pt < double(cd.ring->firstPoint()) - 0.5 || pt > double(cd.ring->endPoint() - 1) + 0.5)
                    return 0;
                ok = true;
                return quint64(qBound(double(cd.ring->firstPoint()), std::round(pt), double(cd.ring->endPoint() - 1)));
            }
            if (cd.ring && cd.ring->available() > 0) {
                const quint32 n = cd.ring->available();
                const double pt = double(n - 1) - (m_model->captureEndMs() - tMs) * cd.sampleRate / 1000.0;
                if (pt < -0.5 || pt > double(n - 1) + 0.5) return 0;
                ok = true;
                return quint64(qBound(0.0, std::round(pt), double(n - 1)));
            }
        }
        return 0;
    };

    for (int i = 0; i < m_cursorState.groups.size(); ++i) {
        const CursorGroup &g = m_cursorState.groups.at(i);
        if (!g.showsX()) continue;
        const auto cols = cursorGroupColors(g.id);
        const double tA = g.timeInitialized
            ? g.timeAMs
            : (winStartMs + qBound(0.0, g.screenRatioXA, 1.0) * winSpanMs);
        const double tB = g.timeInitialized
            ? g.timeBMs
            : (winStartMs + qBound(0.0, g.screenRatioXB, 1.0) * winSpanMs);

        for (int cid = 1; cid <= 2; ++cid) {
            ActiveTimeCursorInfo info;
            info.ref = {g.id, cid};
            info.groupIndex = i;
            info.shortLabel = info.ref.shortLabel();
            info.color = (cid == 1) ? cols.first : cols.second;
            info.timeMs = (cid == 1) ? tA : tB;
            info.hasAbsoluteTime = hasAbs;
            info.utcEpochNs = hasAbs ? recordUtcAtMs(info.timeMs) : -1;
            info.sampleIndex = computeSampleIndex(info.timeMs, info.hasSampleIndex);
            info.isActiveGroup = (i == m_cursorState.activeGroup);
            out.append(info);
        }
    }
    return out;
}

bool WaveformWidget::resolveTimeCursor(const CursorRef &ref, ActiveTimeCursorInfo *outInfo) const
{
    if (!ref.isValid()) return false;
    const auto list = activeTimeCursors();
    for (const auto &item : list) {
        if (item.ref == ref) {
            if (outInfo) *outInfo = item;
            return true;
        }
    }
    return false;
}

CursorRef WaveformWidget::lastInteractedTimeCursor() const
{
    const auto list = activeTimeCursors();
    if (list.isEmpty()) return {};
    if (m_lastTouchedCursor.isValid()) {
        for (const auto &item : list) {
            if (item.ref == m_lastTouchedCursor) return item.ref;
        }
    }
    const int actId = activeCursorGroup().id;
    const CursorRef pref{actId, (m_selectedCursorId == 2) ? 2 : 1};
    for (const auto &item : list) {
        if (item.ref == pref) return item.ref;
    }
    for (const auto &item : list) {
        if (item.isActiveGroup) return item.ref;
    }
    return list.first().ref;
}

CursorChannelSample WaveformWidget::sampleChannelAtTimeMs(int src, double tMs, bool computeSlopeAndT0) const
{
    CursorChannelSample out;
    if (!std::isfinite(tMs)) return out;

    // 非索引实时环形缓冲单次读取快路径（单次读取 + AVX2 均值同时解出 val / vPrev / vNext，并缓存 t=0 值）
    if (!m_recordReplay && m_model && src >= 0 && src < m_model->numChannels() &&
        !m_model->capturePreview().received && !m_model->completedCapture().received) {
        const auto &channel = m_model->channelInfo(src);
        if (!channel.offlineData && channel.ring && !channel.ring->indexed() && channel.sampleRate > 0.0) {
            const auto &ring = *channel.ring;
            const quint32 avail = ring.available();
            if (avail < 2) return out;
            const ChannelConditionParams cparams = channel.conditionParams(channel.hwAcCoupled);
            const AcqProcessMode acqMode = m_model->acqProcessMode();
            const bool needFilter = (cparams.bwLimitHz > 0 && cparams.sampleRate > 0.0) ||
                                    (acqMode == AcqProcessMode::HiRes);
            if (!needFilter) {
                const double backFloat = (m_model->captureEndMs() - tMs) * channel.sampleRate / 1000.0;
                if (backFloat < -0.5 || backFloat > double(avail - 1) + 0.5) return out;
                const double clampedBack = qBound(0.0, backFloat, double(avail - 1));
                const bool grounded = (cparams.coupling == CouplingMode::GND);
                if (grounded) {
                    out.valid = true;
                    out.value = 0.0;
                    if (computeSlopeAndT0) {
                        out.hasSlope = true;
                        out.slopePerSec = 0.0;
                        const double back0 = m_model->captureEndMs() * channel.sampleRate / 1000.0;
                        if (back0 >= -0.5 && back0 <= double(avail - 1) + 0.5) {
                            out.hasT0Delta = true;
                            out.deltaFromT0 = 0.0;
                        }
                    }
                    return out;
                }
                const bool softAc = (cparams.coupling == CouplingMode::AC && !cparams.hardwareAcApplied);
                const quint32 halfWin = softAc ? 2048u : 3u;
                const quint64 backFloor = quint64(std::floor(clampedBack));
                const quint64 backStart = (backFloor > halfWin) ? (backFloor - halfWin) : 0ULL;
                const quint32 wantCount = qMin<quint32>(halfWin * 2u + 4u, quint32(avail - backStart));
                if (m_sampleScratch.size() < int(wantCount))
                    m_sampleScratch.resize(int(wantCount));
                const quint32 got = ring.readWindowBack(m_sampleScratch.data(), wantCount, backStart);
                if (got < 1) return out;
                const qint16 *rawPtr = m_sampleScratch.constData();
                const double scale = ScopeDsp::effectiveScale(cparams);
                double mean = 0.0;
                if (softAc) {
                    qint16 mn = 0, mx = 0;
                    qint64 sum = 0;
                    ScopeSimd::minMaxSumI16(rawPtr, int(got), mn, mx, sum);
                    mean = double(sum) / double(got);
                }
                auto evalLocal = [&](double idx, double &vOut) -> bool {
                    if (idx < -0.5 || idx > double(got - 1) + 0.5) return false;
                    const double c = qBound(0.0, idx, double(got - 1));
                    const int i0 = qBound(0, int(std::floor(c)), int(got) - 1);
                    const int i1 = qMin(i0 + 1, int(got) - 1);
                    const double f = qBound(0.0, c - double(i0), 1.0);
                    const double s = double(rawPtr[i0]) * (1.0 - f) + double(rawPtr[i1]) * f;
                    vOut = softAc ? ((s - mean) * scale) : (s * scale + cparams.offsetV);
                    return std::isfinite(vOut);
                };
                const double localIdx = double(got - 1) - (clampedBack - double(backStart));
                double val = 0.0;
                if (!evalLocal(localIdx, val)) return out;
                out.valid = true;
                out.value = val;
                if (!computeSlopeAndT0) return out;

                const double stepMs = qMax(1000.0 / channel.sampleRate, 1e-6);
                const double stepPts = stepMs * channel.sampleRate / 1000.0;
                double vPrev = 0.0, vNext = 0.0;
                const bool okPrev = (backFloat + stepPts <= double(avail - 1) + 0.5) && evalLocal(localIdx - stepPts, vPrev);
                const bool okNext = (backFloat - stepPts >= -0.5) && evalLocal(localIdx + stepPts, vNext);
                if (okPrev && okNext) {
                    out.hasSlope = true;
                    out.slopePerSec = (vNext - vPrev) / (2.0 * stepMs * 1e-3);
                } else if (okNext) {
                    out.hasSlope = true;
                    out.slopePerSec = (vNext - val) / (stepMs * 1e-3);
                } else if (okPrev) {
                    out.hasSlope = true;
                    out.slopePerSec = (val - vPrev) / (stepMs * 1e-3);
                }

                // T0 参考值按 (dataVersion, ringWritten, avail, 配置) 缓存，拖动光标零重复读取
                auto &tc = m_t0Cache[src];
                const quint64 dVer = m_model->dataVersion();
                const quint64 rW = ring.totalWritten();
                const double capEnd = m_model->captureEndMs();
                const bool t0Hit = tc.valid && tc.dataVersion == dVer && tc.ringWritten == rW &&
                    tc.ringAvail == avail && qFuzzyCompare(1.0 + tc.captureEndMs, 1.0 + capEnd) &&
                    tc.coupling == int(cparams.coupling) && tc.hwAc == cparams.hardwareAcApplied &&
                    tc.bwLimitHz == cparams.bwLimitHz && qFuzzyCompare(1.0 + tc.offsetV, 1.0 + cparams.offsetV) &&
                    qFuzzyCompare(1.0 + tc.probe, 1.0 + cparams.probe) && tc.inverted == cparams.inverted &&
                    tc.acqMode == int(acqMode);
                if (!t0Hit) {
                    tc.valid = true;
                    tc.dataVersion = dVer;
                    tc.ringWritten = rW;
                    tc.ringAvail = avail;
                    tc.captureEndMs = capEnd;
                    tc.coupling = int(cparams.coupling);
                    tc.hwAc = cparams.hardwareAcApplied;
                    tc.bwLimitHz = cparams.bwLimitHz;
                    tc.offsetV = cparams.offsetV;
                    tc.probe = cparams.probe;
                    tc.inverted = cparams.inverted;
                    tc.acqMode = int(acqMode);
                    double v0 = 0.0;
                    tc.hasValue = sampleValueAtTimeMs(src, 0.0, &v0) && std::isfinite(v0);
                    tc.value = v0;
                }
                if (tc.hasValue) {
                    out.hasT0Delta = true;
                    out.deltaFromT0 = val - tc.value;
                }
                return out;
            }
        }
    }

    double val = std::numeric_limits<double>::quiet_NaN();
    if (!sampleValueAtTimeMs(src, tMs, &val) || !std::isfinite(val))
        return out;
    out.valid = true;
    out.value = val;

    double sampleRate = 0.0;
    if (m_recordReplay) {
        sampleRate = double(m_recordSampleRate);
        if (m_replayRecord && m_recordSampleRate > 0) {
            const double targetPt = (tMs + m_recordTriggerMs) * double(m_recordSampleRate) / 1000.0;
            const double clampedPt = qBound(0.0, targetPt, double(qMax<quint64>(1, m_recordPoints) - 1));
            auto checkApproxInWindow = [&](const SmbReplayWindow &win) -> bool {
                for (const auto &span : win.spans) {
                    if (src < 0 || src >= span.channels.size() || span.channels.at(src).isEmpty()) continue;
                    if (clampedPt >= double(span.firstPoint) && clampedPt < double(span.firstPoint + span.pointCount)) {
                        out.approximate = (span.bucketPoints > 1u);
                        return true;
                    }
                }
                return false;
            };
            if (!(m_zoomEnabled && !m_recordZoomWindow.spans.isEmpty() && checkApproxInWindow(m_recordZoomWindow)))
                checkApproxInWindow(m_recordWindow);
        }
    } else if (m_model) {
        if (src == WaveformModel::kMathChannelIndex) {
            cachedMathSeries(&sampleRate);
        } else if (src >= WaveformModel::kMathChannelIndex + 1 &&
                   src < WaveformModel::kMathChannelIndex + 1 + WaveformModel::kRefCount) {
            sampleRate = m_model->refWaveform(src - (WaveformModel::kMathChannelIndex + 1)).sampleRate;
        } else if (src >= 0 && src < m_model->numChannels()) {
            const auto &completed = m_model->completedCapture();
            const auto &preview = m_model->capturePreview();
            if (preview.received && preview.sampleRate > 0) sampleRate = double(preview.sampleRate);
            else if (completed.received && completed.sampleRate > 0) sampleRate = double(completed.sampleRate);
            else sampleRate = m_model->channel(src).sampleRate;
        }
    }

    if (!computeSlopeAndT0)
        return out;

    if (!out.approximate && sampleRate > 0.0) {
        const double stepMs = qMax(1000.0 / sampleRate, 1e-6);
        double vPrev = 0.0, vNext = 0.0;
        const bool okPrev = sampleValueAtTimeMs(src, tMs - stepMs, &vPrev) && std::isfinite(vPrev);
        const bool okNext = sampleValueAtTimeMs(src, tMs + stepMs, &vNext) && std::isfinite(vNext);
        if (okPrev && okNext) {
            out.hasSlope = true;
            out.slopePerSec = (vNext - vPrev) / (2.0 * stepMs * 1e-3);
        } else if (okNext) {
            out.hasSlope = true;
            out.slopePerSec = (vNext - val) / (stepMs * 1e-3);
        } else if (okPrev) {
            out.hasSlope = true;
            out.slopePerSec = (val - vPrev) / (stepMs * 1e-3);
        }
    }

    double v0 = 0.0;
    if (sampleValueAtTimeMs(src, 0.0, &v0) && std::isfinite(v0)) {
        out.hasT0Delta = true;
        out.deltaFromT0 = val - v0;
    }
    return out;
}

QString WaveformWidget::formatTimeCursorLabel(const ActiveTimeCursorInfo &info, bool includeTz) const
{
    if (m_absoluteTimeMode && info.hasAbsoluteTime && info.utcEpochNs >= 0) {
        return formatDisplayEpochNsClock(info.utcEpochNs, 9, includeTz);
    }
    return ScopeDsp::formatSiValue(info.timeMs / 1000.0, QStringLiteral("s"), 4);
}

void WaveformWidget::ensureDefaultTimeCursorEnabled()
{
    m_cursorState.normalize();
    if (!m_cursorOverlayEnabled)
        m_cursorOverlayEnabled = true;
    if (m_xyEnabled) {
        update();
        return;
    }
    CursorGroup &g = activeCursorGroupMutable();
    if (!g.enabled) g.enabled = true;
    if (!g.showsX()) {
        g.mode = (g.mode == CursorY) ? CursorAll : CursorX;
    }
    ensureAllCursorGroupsInitialized();
    m_lastTouchedCursor = {g.id, 1};
    emit cursorModeChanged(g.mode);
    notifyActiveCursorLegacySignals(m_cursorState.activeGroup);
    emit cursorStateChanged();
    update();
}

void WaveformWidget::drawOffscreenPill(QPainter &p, const QRect &pr, int groupIdx, int cursorId,
                                       const QString &text, Qt::Edge edge, double coord, const QColor &col) const
{
    QFontMetrics fm(p.font());
    const int pw = fm.horizontalAdvance(text) + 12;
    const int ph = fm.height() + 4;
    QRect box;
    if (edge == Qt::LeftEdge) {
        const int y = qBound(pr.top() + 4, qRound(coord) - ph / 2, pr.bottom() - ph - 4);
        box = QRect(pr.left() + 4, y, pw, ph);
    } else if (edge == Qt::RightEdge) {
        const int y = qBound(pr.top() + 4, qRound(coord) - ph / 2, pr.bottom() - ph - 4);
        box = QRect(pr.right() - pw - 4, y, pw, ph);
    } else if (edge == Qt::TopEdge) {
        const int x = qBound(pr.left() + 4, qRound(coord) - pw / 2, pr.right() - pw - 4);
        box = QRect(x, pr.top() + 4, pw, ph);
    } else {
        const int x = qBound(pr.left() + 4, qRound(coord) - pw / 2, pr.right() - pw - 4);
        box = QRect(x, pr.bottom() - ph - 4, pw, ph);
    }
    p.save();
    p.setPen(QPen(col, 1.0));
    p.setBrush(QColor(0x0D, 0x15, 0x22, 230));
    p.drawRoundedRect(box, 2, 2);
    p.setPen(col);
    p.drawText(box, Qt::AlignCenter, text);
    p.restore();
    m_cursorHits.append({CursorHitTarget::OffscreenEdge, groupIdx, cursorId, box});
}

void WaveformWidget::drawCursorReadoutCard(QPainter &p, const QRect &pr, const QVector<CursorGroupReadout> &readouts) const
{
    if (!m_cursorState.showReadoutCard) return;
    QVector<CursorGroupReadout> activeList;
    for (const auto &ro : readouts) {
        if (ro.mode != CursorOff) activeList.append(ro);
    }
    if (activeList.isEmpty()) return;

    p.save();
    QFont cardFont(QStringLiteral("Consolas"));
    cardFont.setPointSizeF(8.2);
    p.setFont(cardFont);
    QFontMetrics fm(cardFont);

    struct LineItem {
        QString text;
        QColor color;
    };
    QVector<LineItem> lines;
    const auto fmtVal = [](bool ok, double v, const QString &unit) -> QString {
        return ok ? ScopeDsp::formatSiValue(v, unit, 4) : QStringLiteral("--");
    };

    for (const auto &ro : activeList) {
        const auto cols = cursorGroupColors(ro.groupId);
        const bool isAct = (ro.groupIndex == m_cursorState.activeGroup);
        const QString modeTag = (ro.mode == 1) ? QStringLiteral("X")
                              : (ro.mode == 2) ? QStringLiteral("Y")
                              : (ro.mode == 3) ? QStringLiteral("XY")
                              : QStringLiteral("跟踪");
        const QString srcText = ro.xyPlotMode
            ? QStringLiteral("%1/%2").arg(formatAnalogChannelLabel(ro.sourceA), formatAnalogChannelLabel(ro.sourceB))
            : (ro.mode == CursorTrack && ro.sourceA != ro.sourceB)
                ? QStringLiteral("%1/%2").arg(formatSourceLabel(ro.sourceA), formatSourceLabel(ro.sourceB))
                : formatSourceLabel(ro.sourceA);

        lines.append({QStringLiteral("%1G%2 [%3] %4")
                          .arg(isAct ? QStringLiteral("▶ ") : QStringLiteral("  "))
                          .arg(ro.groupId).arg(modeTag, srcText),
                      isAct ? QColor(QStringLiteral("#EAF6FC")) : QColor(QStringLiteral("#9EB2C7"))});

        if (ro.xyPlotMode) {
            if (ro.mode == 1 || ro.mode == 3 || ro.mode == 4) {
                lines.append({QStringLiteral("  A X:%1  B X:%2")
                                  .arg(fmtVal(true, ro.xA, ro.unitX), fmtVal(true, ro.xB, ro.unitX)),
                              cols.first});
            }
            if (ro.mode == 2 || ro.mode == 3) {
                lines.append({QStringLiteral("  A Y:%1  B Y:%2")
                                  .arg(fmtVal(true, ro.yA, ro.unitY), fmtVal(true, ro.yB, ro.unitY)),
                              cols.second});
            }
            if (ro.mode == 3) {
                lines.append({QStringLiteral("  ΔX:%1  ΔY:%2  k:%3")
                                  .arg(fmtVal(true, qAbs(ro.deltaX), ro.unitX),
                                       fmtVal(true, qAbs(ro.deltaY), ro.unitY),
                                       formatSlopeSi(ro.slope, ro.unitY, false)),
                              QColor(QStringLiteral("#D8E6F5"))});
                lines.append({QStringLiteral("  R1:%1 %2°  R2:%3 %4°  Δθ:%5°")
                                  .arg(fmtVal(true, ro.rA, ro.unitY))
                                  .arg(ro.thetaADeg, 0, 'f', 1)
                                  .arg(fmtVal(true, ro.rB, ro.unitY))
                                  .arg(ro.thetaBDeg, 0, 'f', 1)
                                  .arg(ro.deltaThetaDeg, 0, 'f', 1),
                              QColor(QStringLiteral("#79D0EE"))});
            }
        } else {
            const bool showX = (ro.mode == 1 || ro.mode == 3 || ro.mode == 4);
            const bool showY = (ro.mode == 2 || ro.mode == 3 || ro.mode == 4);
            QString aTxt = QStringLiteral("  A:");
            QString bTxt = QStringLiteral("  B:");
            if (showX) {
                aTxt += QStringLiteral(" t=%1").arg(m_absoluteTimeMode && canShowAbsoluteTime() ? formatDisplayEpochNsClock(recordUtcAtMs(ro.xA), 9, true) : ScopeDsp::formatSiValue(ro.xA / 1000.0, QStringLiteral("s"), 4));
                bTxt += QStringLiteral(" t=%1").arg(m_absoluteTimeMode && canShowAbsoluteTime() ? formatDisplayEpochNsClock(recordUtcAtMs(ro.xB), 9, true) : ScopeDsp::formatSiValue(ro.xB / 1000.0, QStringLiteral("s"), 4));
            }
            if (showY) {
                aTxt += QStringLiteral(" y=%1").arg(fmtVal(ro.validA, ro.yA, ro.unitY));
                bTxt += QStringLiteral(" y=%1").arg(fmtVal(ro.validB, ro.yB, sourceUnit(ro.sourceB)));
            }
            lines.append({aTxt, cols.first});
            lines.append({bTxt, cols.second});

            QStringList dParts;
            if (showX) {
                dParts << QStringLiteral("Δt=%1").arg(ScopeDsp::formatSiValue(qAbs(ro.deltaX) / 1000.0, QStringLiteral("s"), 4));
                if (std::isfinite(ro.invDeltaX))
                    dParts << QStringLiteral("1/Δt=%1").arg(ScopeDsp::formatSiValue(ro.invDeltaX, QStringLiteral("Hz"), 4));
            }
            if (showY) {
                const QString dYStr = (ro.validA && ro.validB)
                    ? ScopeDsp::formatSiValue(qAbs(ro.deltaY), ro.unitY, 4) : QStringLiteral("--");
                dParts << QStringLiteral("ΔV=%1").arg(dYStr);
            }
            if ((ro.mode == 3 || ro.mode == 4) && std::isfinite(ro.slope))
                dParts << QStringLiteral("斜率=%1").arg(formatSlopeSi(ro.slope, ro.unitY, true));
            lines.append({QStringLiteral("  ") + dParts.join(QStringLiteral("  ")), QColor(QStringLiteral("#D8E6F5"))});

            if (isAct && !ro.allChannelProbes.isEmpty()) {
                lines.append({QStringLiteral("  ── 全通道探针 (%1) ──").arg(ro.allChannelProbes.size()),
                              QColor(QStringLiteral("#8EA2B8"))});
                const int maxShow = 8;
                const int shown = qMin(maxShow, ro.allChannelProbes.size());
                for (int k = 0; k < shown; ++k) {
                    const auto &prRow = ro.allChannelProbes.at(k);
                    const QString sa = fmtVal(prRow.validA, prRow.valA, prRow.unit);
                    const QString sb = fmtVal(prRow.validB, prRow.valB, prRow.unit);
                    const QString sd = (prRow.validA && prRow.validB)
                        ? ScopeDsp::formatSiValue(prRow.valB - prRow.valA, prRow.unit, 3) : QStringLiteral("--");
                    lines.append({QStringLiteral("  %1: A %2 | B %3 | Δ %4")
                                      .arg(prRow.label, -4).arg(sa, -9).arg(sb, -9).arg(sd),
                                  prRow.color.lighter(115)});
                }
                if (ro.allChannelProbes.size() > maxShow) {
                    lines.append({QStringLiteral("  …另有 %1 路").arg(ro.allChannelProbes.size() - maxShow),
                                  QColor(QStringLiteral("#8598AE"))});
                }
            }
        }
    }

    int maxW = fm.horizontalAdvance(QStringLiteral("光标读数 (拖动可移位)"));
    for (const auto &ln : lines)
        maxW = qMax(maxW, fm.horizontalAdvance(ln.text));

    const int lineH = fm.height() + 2;
    const int headerH = fm.height() + 8;
    const int cardW = qMin(pr.width() - 16, maxW + 18);
    const int cardH = qMin(pr.height() - 16, headerH + lines.size() * lineH + 10);
    if (cardW < 80 || cardH < 40) {
        p.restore();
        return;
    }

    int x0 = pr.right() - cardW - 10;
    const QRect badgeArea = m_xyEnabled ? xyPlotSquare(pr) : pr;
    int y0 = badgeArea.top() + 44;
    if (m_cursorState.cardNormPos.x() >= 0.0 && m_cursorState.cardNormPos.y() >= 0.0) {
        x0 = pr.left() + qRound(qBound(0.0, m_cursorState.cardNormPos.x(), 1.0) * qMax(1, pr.width() - cardW));
        y0 = pr.top() + qRound(qBound(0.0, m_cursorState.cardNormPos.y(), 1.0) * qMax(1, pr.height() - cardH));
    }
    x0 = qBound(pr.left() + 6, x0, qMax(pr.left() + 6, pr.right() - cardW - 6));
    y0 = qBound(pr.top() + 6, y0, qMax(pr.top() + 6, pr.bottom() - cardH - 6));

    const QRect cardRect(x0, y0, cardW, cardH);
    const QRect headerRect(x0, y0, cardW, headerH);
    m_cursorCardRect = cardRect;
    m_cursorCardHeaderRect = headerRect;

    p.setClipRect(cardRect);
    p.setPen(QPen(QColor(QStringLiteral("#2A4560")), 1.0));
    p.setBrush(QColor(0x09, 0x11, 0x1B, 222));
    p.drawRoundedRect(cardRect.adjusted(0, 0, -1, -1), 6, 6);

    p.fillRect(headerRect.adjusted(1, 1, -1, 0), QColor(0x11, 0x1E, 0x2F, 232));
    p.setPen(QColor(QStringLiteral("#233A52")));
    p.drawLine(cardRect.left() + 1, headerRect.bottom(), cardRect.right() - 1, headerRect.bottom());

    p.setPen(QColor(QStringLiteral("#9BC8E2")));
    const QString title = QStringLiteral("光标读数 · %1")
        .arg(m_cursorState.anchor == CursorAnchor::Waveform ? QStringLiteral("锁波形") : QStringLiteral("锁屏幕"));
    p.drawText(headerRect.adjusted(8, 0, -8, 0), Qt::AlignVCenter | Qt::AlignLeft, title);

    int cy = headerRect.bottom() + 4;
    for (const auto &ln : lines) {
        if (cy + lineH > cardRect.bottom() - 2) break;
        p.setPen(ln.color);
        p.drawText(QRect(cardRect.left() + 8, cy, cardRect.width() - 16, lineH),
                   Qt::AlignVCenter | Qt::AlignLeft, ln.text);
        cy += lineH;
    }
    p.restore();
}

void WaveformWidget::drawCursors(QPainter &p, const QRect &pr)
{
    m_cursorHits.clear();
    m_cursorCardRect = QRect();
    m_cursorCardHeaderRect = QRect();
    if (!m_cursorOverlayEnabled || !pr.isValid()) return;

    const_cast<WaveformWidget *>(this)->ensureAllCursorGroupsInitialized();

    QFont f = p.font();
    f.setPointSize(8);
    p.setFont(f);
    const QFontMetrics fm(f);

    const QRect area = m_xyEnabled ? xyPlotSquare(pr) : pr;
    const QVector<CursorGroupReadout> readouts = cursorReadouts();

    for (int gi = 0; gi < m_cursorState.groups.size(); ++gi) {
        const CursorGroup &g = m_cursorState.groups.at(gi);
        if (!g.enabled || g.mode == CursorOff) continue;
        const CursorGroupReadout &ro = readouts.at(gi);
        const bool isAct = (gi == m_cursorState.activeGroup);
        const auto pairCols = cursorGroupColors(g.id);
        QColor cols[2] = {pairCols.first, pairCols.second};
        if (!isAct) {
            cols[0].setAlpha(185);
            cols[1].setAlpha(185);
        }
        const Qt::PenStyle lineStyle = isAct ? Qt::DashLine : Qt::DotLine;
        const double lineWidth = isAct ? 1.2 : 1.0;

        double xs[2] = {0.0, 0.0};
        double ys[2] = {0.0, 0.0};
        bool xIn[2] = {false, false};
        bool yIn[2] = {false, false};

        if (m_xyEnabled) {
            xs[0] = xyValueToX(m_xyChX, g.xyXA, area);
            xs[1] = xyValueToX(m_xyChX, g.xyXB, area);
            ys[0] = xyValueToY(m_xyChY, g.xyYA, area);
            ys[1] = xyValueToY(m_xyChY, g.xyYB, area);
        } else {
            xs[0] = timeMsToX(g.timeAMs, area);
            xs[1] = timeMsToX(g.timeBMs, area);
            const int srcA = g.sourceA;
            const int srcB = g.effectiveSourceB();
            ys[0] = voltageToYForChannel(srcA, (g.mode == CursorTrack) ? ro.yA : g.voltA, area);
            ys[1] = voltageToYForChannel(srcB, (g.mode == CursorTrack) ? ro.yB : g.voltB, area);
        }

        const bool showX = g.showsX();
        const bool showY = g.showsY();
        const QString xLabels[2] = {QStringLiteral("A%1").arg(g.id), QStringLiteral("B%1").arg(g.id)};
        const QString yLabels[2] = {QStringLiteral("Y%1A").arg(g.id), QStringLiteral("Y%1B").arg(g.id)};

        if (showX) {
            for (int i = 0; i < 2; ++i) {
                const int cid = i + 1;
                const int ix = qRound(xs[i]);
                const int offY = area.bottom() - 52 - gi * 24 - i * 20;
                if (ix < area.left()) {
                    drawOffscreenPill(p, area, gi, cid, QStringLiteral("◀ ") + xLabels[i],
                                      Qt::LeftEdge, offY, cols[i]);
                    continue;
                }
                if (ix > area.right()) {
                    drawOffscreenPill(p, area, gi, cid, xLabels[i] + QStringLiteral(" ▶"),
                                      Qt::RightEdge, offY, cols[i]);
                    continue;
                }
                xIn[i] = true;
                p.setPen(QPen(cols[i], lineWidth, lineStyle));
                p.drawLine(QPointF(xs[i], area.top()), QPointF(xs[i], area.bottom()));

                const int tw = fm.horizontalAdvance(xLabels[i]) + 8;
                const int th = fm.height() + 3;
                const int hTop = area.top() + 2 + (gi % 2) * (th + 2);
                const QRect handle(qBound(area.left() + 1, ix - tw / 2, area.right() - tw - 1), hTop, tw, th);
                p.setPen(cols[i]);
                p.setBrush(QColor(0x0A, 0x11, 0x1B, 225));
                p.drawRoundedRect(handle, 2, 2);
                p.drawText(handle, Qt::AlignCenter, xLabels[i]);

                m_cursorHits.append({CursorHitTarget::HandleX, gi, cid, handle.adjusted(-3, -3, 3, 3)});
                m_cursorHits.append({CursorHitTarget::LineX, gi, cid, QRect(ix - 6, area.top(), 13, area.height())});

                // 跟踪模式绘制水平十字参考线与靶标点
                if (g.mode == CursorTrack && !m_xyEnabled) {
                    const bool ok = (i == 0) ? ro.validA : ro.validB;
                    const double val = (i == 0) ? ro.yA : ro.yB;
                    if (ok && std::isfinite(ys[i])) {
                        const double cy = qBound(double(area.top()), ys[i], double(area.bottom()));
                        QColor hCol = cols[i];
                        hCol.setAlpha(isAct ? 110 : 65);
                        p.setPen(QPen(hCol, 1.0, Qt::DotLine));
                        p.drawLine(QPointF(area.left(), cy), QPointF(area.right(), cy));

                        p.save();
                        p.setRenderHint(QPainter::Antialiasing, true);
                        p.setPen(QPen(cols[i], 1.6));
                        p.setBrush(QColor(0x08, 0x0C, 0x14, 230));
                        QPolygonF diamond;
                        diamond << QPointF(xs[i], cy - 5.5) << QPointF(xs[i] + 5.5, cy)
                                << QPointF(xs[i], cy + 5.5) << QPointF(xs[i] - 5.5, cy);
                        p.drawPolygon(diamond);
                        p.restore();

                        const QString tag = ScopeDsp::formatSiValue(val, sourceUnit((i == 0) ? ro.sourceA : ro.sourceB), 4);
                        const int bw = fm.horizontalAdvance(tag) + 8;
                        const int bh = fm.height() + 3;
                        const int bx = (ix + 8 + bw <= area.right()) ? (ix + 8) : qMax(area.left() + 2, ix - bw - 8);
                        const int by = qBound(area.top() + 2, qRound(cy) - bh / 2, area.bottom() - bh - 2);
                        const QRect tagBox(bx, by, bw, bh);
                        p.setPen(QPen(cols[i], 1.0));
                        p.setBrush(QColor(0x0B, 0x12, 0x1D, 225));
                        p.drawRoundedRect(tagBox, 2, 2);
                        p.setPen(cols[i]);
                        p.drawText(tagBox, Qt::AlignCenter, tag);
                    }
                }
            }

            if (g.mode == CursorTrack && !m_xyEnabled && isAct && !ro.allChannelProbes.isEmpty()) {
                p.save();
                p.setRenderHint(QPainter::Antialiasing, true);
                for (const auto &prRow : ro.allChannelProbes) {
                    if (xIn[0] && prRow.validA) {
                        const double py = qBound(double(area.top()), voltageToYForChannel(prRow.source, prRow.valA, area), double(area.bottom()));
                        p.setPen(QPen(cols[0], 1.2));
                        p.setBrush(prRow.color);
                        p.drawEllipse(QPointF(xs[0], py), 3.2, 3.2);
                    }
                    if (xIn[1] && prRow.validB) {
                        const double py = qBound(double(area.top()), voltageToYForChannel(prRow.source, prRow.valB, area), double(area.bottom()));
                        p.setPen(QPen(cols[1], 1.2));
                        p.setBrush(prRow.color);
                        p.drawEllipse(QPointF(xs[1], py), 3.2, 3.2);
                    }
                }
                p.restore();
            }
        }

        if (showY) {
            for (int i = 0; i < 2; ++i) {
                const int cid = i + 1;
                const int iy = qRound(ys[i]);
                if (iy < area.top()) {
                    drawOffscreenPill(p, area, gi, cid, QStringLiteral("▲ ") + yLabels[i],
                                      Qt::TopEdge, area.left() + 60 + gi * 44 + i * 28, cols[i]);
                    continue;
                }
                if (iy > area.bottom()) {
                    drawOffscreenPill(p, area, gi, cid, yLabels[i] + QStringLiteral(" ▼"),
                                      Qt::BottomEdge, area.left() + 60 + gi * 44 + i * 28, cols[i]);
                    continue;
                }
                yIn[i] = true;
                p.setPen(QPen(cols[i], lineWidth, lineStyle));
                p.drawLine(QPointF(area.left(), ys[i]), QPointF(area.right(), ys[i]));

                const int tw = fm.horizontalAdvance(yLabels[i]) + 8;
                const int th = fm.height() + 3;
                const int hLeft = area.left() + 2 + (gi % 2) * (tw + 2);
                const QRect handle(hLeft, qBound(area.top() + 1, iy - th / 2, area.bottom() - th - 1), tw, th);
                p.setPen(cols[i]);
                p.setBrush(QColor(0x0A, 0x11, 0x1B, 225));
                p.drawRoundedRect(handle, 2, 2);
                p.drawText(handle, Qt::AlignCenter, yLabels[i]);

                m_cursorHits.append({CursorHitTarget::HandleY, gi, cid, handle.adjusted(-3, -3, 3, 3)});
                m_cursorHits.append({CursorHitTarget::LineY, gi, cid, QRect(area.left(), iy - 6, area.width(), 13)});
            }
        }

        // XY / 十字交点拖拽圆环
        if (showX && showY) {
            for (int i = 0; i < 2; ++i) {
                if (!xIn[i] || !yIn[i]) continue;
                const int cid = i + 1;
                const int ix = qRound(xs[i]);
                const int iy = qRound(ys[i]);
                p.save();
                p.setRenderHint(QPainter::Antialiasing, true);
                p.setPen(QPen(cols[i], 1.8));
                p.setBrush(QColor(0x08, 0x0C, 0x14, 200));
                p.drawEllipse(QPointF(xs[i], ys[i]), 5.5, 5.5);
                p.restore();
                m_cursorHits.append({CursorHitTarget::Intersect, gi, cid, QRect(ix - 8, iy - 8, 17, 17)});
            }
        }
    }

    drawCursorReadoutCard(p, pr, readouts);
}

void WaveformWidget::setCursorState(const CursorWorkspaceState &state)
{
    m_cursorState = state;
    m_cursorState.normalize();
    ensureAllCursorGroupsInitialized();
    syncCursorsOnViewChange();
    const CursorGroup &ag = activeCursorGroup();
    m_trackChannel = ag.sourceA;
    emit cursorModeChanged(ag.mode);
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setActiveCursorGroupIndex(int index)
{
    m_cursorState.normalize();
    const int clamped = qBound(0, index, m_cursorState.groups.size() - 1);
    if (m_cursorState.activeGroup == clamped) return;
    m_cursorState.activeGroup = clamped;
    m_trackChannel = activeCursorGroup().sourceA;
    if (activeCursorGroup().showsX())
        m_lastTouchedCursor = {activeCursorGroup().id, (m_selectedCursorId == 2) ? 2 : 1};
    emit cursorModeChanged(activeCursorGroup().mode);
    notifyActiveCursorLegacySignals(m_cursorState.activeGroup);
    emit cursorStateChanged();
    update();
}

int WaveformWidget::addCursorGroup()
{
    m_cursorState.normalize();
    if (m_cursorState.groups.size() >= kMaxCursorGroups)
        return m_cursorState.activeGroup;

    QSet<int> usedIds;
    for (const auto &g : m_cursorState.groups) usedIds.insert(g.id);
    int newId = 1;
    while (newId <= kMaxCursorGroups && usedIds.contains(newId)) ++newId;

    const CursorGroup &prev = activeCursorGroup();
    CursorGroup g;
    g.id = qBound(1, newId, kMaxCursorGroups);
    g.enabled = true;
    g.mode = (prev.mode != CursorOff) ? prev.mode : int(CursorTrack);
    g.sourceA = prev.sourceA;
    g.sourceB = prev.sourceB;
    g.sameSource = prev.sameSource;
    const double step = 0.06 * double(m_cursorState.groups.size());
    g.screenRatioXA = qBound(0.08, 0.22 + step, 0.45);
    g.screenRatioXB = qBound(0.55, 0.78 - step, 0.92);
    g.screenRatioYA = qBound(-0.8, 0.45 - step, 0.8);
    g.screenRatioYB = qBound(-0.8, -0.45 + step, 0.8);

    const QRect pr = mainPlotRect();
    ensureGroupInitialized(g, pr, 0.0);
    m_cursorState.groups.append(g);
    m_cursorState.activeGroup = m_cursorState.groups.size() - 1;
    m_trackChannel = g.sourceA;
    syncCursorsOnViewChange();
    emit cursorModeChanged(g.mode);
    emit cursorStateChanged();
    update();
    return m_cursorState.activeGroup;
}

bool WaveformWidget::removeCursorGroup(int index)
{
    m_cursorState.normalize();
    if (m_cursorState.groups.size() <= 1 || index < 0 || index >= m_cursorState.groups.size())
        return false;
    m_cursorState.groups.removeAt(index);
    m_cursorState.activeGroup = qBound(0, m_cursorState.activeGroup, m_cursorState.groups.size() - 1);
    m_trackChannel = activeCursorGroup().sourceA;
    emit cursorModeChanged(activeCursorGroup().mode);
    notifyActiveCursorLegacySignals(m_cursorState.activeGroup);
    emit cursorStateChanged();
    update();
    return true;
}

void WaveformWidget::setCursorGroupMode(int groupIdx, CursorMode mode)
{
    m_cursorState.normalize();
    if (groupIdx < 0 || groupIdx >= m_cursorState.groups.size()) return;
    CursorGroup &g = m_cursorState.groups[groupIdx];
    const int m = qBound(0, int(mode), 4);
    if (g.mode == m) return;
    g.mode = m;
    g.enabled = (m != CursorOff);
    ensureGroupInitialized(g, mainPlotRect(), groupIdx * 0.04);
    syncCursorsOnViewChange();
    if (groupIdx == m_cursorState.activeGroup)
        emit cursorModeChanged(m);
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setCursorGroupSources(int groupIdx, int srcA, int srcB, bool sameSource)
{
    m_cursorState.normalize();
    if (groupIdx < 0 || groupIdx >= m_cursorState.groups.size()) return;
    const int maxSrc = WaveformModel::kMathChannelIndex + WaveformModel::kRefCount;
    CursorGroup &g = m_cursorState.groups[groupIdx];
    g.sourceA = qBound(0, srcA, maxSrc);
    g.sameSource = sameSource;
    g.sourceB = sameSource ? g.sourceA : qBound(0, srcB, maxSrc);
    if (groupIdx == m_cursorState.activeGroup)
        m_trackChannel = g.sourceA;
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setCursorGroupLinkDelta(int groupIdx, bool linked)
{
    m_cursorState.normalize();
    if (groupIdx < 0 || groupIdx >= m_cursorState.groups.size()) return;
    if (m_cursorState.groups[groupIdx].linkDelta == linked) return;
    m_cursorState.groups[groupIdx].linkDelta = linked;
    emit cursorStateChanged();
}

void WaveformWidget::setCursorAnchor(CursorAnchor anchor)
{
    if (m_cursorState.anchor == anchor) return;
    m_cursorState.anchor = anchor;
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setTrackAllVisible(bool enabled)
{
    if (m_cursorState.trackAllVisible == enabled) return;
    m_cursorState.trackAllVisible = enabled;
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setCursorReadoutCardVisible(bool visible)
{
    if (m_cursorState.showReadoutCard == visible) return;
    m_cursorState.showReadoutCard = visible;
    emit cursorStateChanged();
    update();
}

void WaveformWidget::pullActiveCursorsToView()
{
    const QRect pr = mainPlotRect();
    if (!pr.isValid()) return;
    m_cursorState.normalize();
    CursorGroup &g = activeCursorGroupMutable();
    if (g.mode == CursorOff) return;
    if (m_xyEnabled) {
        const QRect sq = xyPlotSquare(pr);
        const double sX = effectiveVerticalScale(m_xyChX);
        const double oX = effectiveVerticalOffset(m_xyChX);
        const double sY = effectiveVerticalScale(m_xyChY);
        const double oY = effectiveVerticalOffset(m_xyChY);
        g.xyXA = -oX + (0.30 - 0.5) * 8.0 * sX;
        g.xyXB = -oX + (0.70 - 0.5) * 8.0 * sX;
        g.xyYA = -oY + (1.0 / 3.0) * 4.0 * sY;
        g.xyYB = -oY + (-1.0 / 3.0) * 4.0 * sY;
        g.xyInitialized = true;
        Q_UNUSED(sq);
    } else {
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, false);
        const double winStartMs = winEndMs - winSpanMs;
        g.timeAMs = winStartMs + 0.30 * winSpanMs;
        g.timeBMs = winStartMs + 0.70 * winSpanMs;
        g.timeInitialized = true;
        const int srcA = g.sourceA;
        const int srcB = g.effectiveSourceB();
        g.voltA = -effectiveVerticalOffset(srcA) + (1.0 / 3.0) * 4.0 * effectiveVerticalScale(srcA);
        g.voltB = -effectiveVerticalOffset(srcB) + (-1.0 / 3.0) * 4.0 * effectiveVerticalScale(srcB);
        g.voltInitialized = true;
    }
    syncCursorsOnViewChange();
    emit cursorStateChanged();
    if (!m_suppressSync)
        emit cursorDragged(1, cursorRatioX(1), cursorRatioY(1));
    update();
}

bool WaveformWidget::extractSourceSeriesForSnap(int src, QVector<double> &outVals,
                                                double &outBaseMs, double &outRate) const
{
    outVals.clear();
    outBaseMs = 0.0;
    outRate = 0.0;
    if (!m_model) return false;

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    if (winSpanMs <= 0.0) return false;

    auto sliceSeries = [&](const QVector<double> &full, double rate, double trigIdxExact) -> bool {
        if (full.size() < 3 || rate <= 0.0) return false;
        const int i0 = qBound(0, int(std::floor(trigIdxExact + winStartMs * rate / 1000.0)), full.size() - 1);
        const int i1 = qBound(i0, int(std::ceil(trigIdxExact + winEndMs * rate / 1000.0)), full.size() - 1);
        if (i1 - i0 < 2) return false;
        outVals = full.mid(i0, i1 - i0 + 1);
        outRate = rate;
        outBaseMs = (double(i0) - trigIdxExact) * 1000.0 / rate;
        return true;
    };

    const int refIdx = src - (WaveformModel::kMathChannelIndex + 1);
    if (refIdx >= 0 && refIdx < WaveformModel::kRefCount) {
        if (m_recordReplay) return false;
        const auto &ref = m_model->refWaveform(refIdx);
        return ref.valid && sliceSeries(ref.values, ref.sampleRate, ref.triggerPointExact);
    }

    if (src == WaveformModel::kMathChannelIndex) {
        if (m_recordReplay) return false;
        double rate = 0.0;
        const QVector<double> &mvals = cachedMathSeries(&rate);
        if (mvals.size() < 3 || rate <= 0.0) return false;
        const auto &completed = m_model->completedCapture();
        const double trigIdx = completed.received
            ? completed.triggerPointExact
            : (double(mvals.size() - 1) - m_model->captureEndMs() * rate / 1000.0);
        return sliceSeries(mvals, rate, trigIdx);
    }

    if (src < 0 || src >= m_model->numChannels()) return false;
    const WaveDataView::ChannelWindow ext =
        WaveDataView::extractChannels(m_model, this, {src}, 16, 131072, false);
    if (!ext.ok || ext.sampleRate <= 0.0) return false;
    const QVector<double> raw = ext.channels.value(src);
    if (raw.size() < 3) return false;
    const int i0 = qBound(0, int(std::floor((winStartMs - ext.baseTimeMs) * ext.sampleRate / 1000.0)), raw.size() - 1);
    const int i1 = qBound(i0, int(std::ceil((winEndMs - ext.baseTimeMs) * ext.sampleRate / 1000.0)), raw.size() - 1);
    if (i1 - i0 < 2) return false;
    outVals = raw.mid(i0, i1 - i0 + 1);
    outRate = ext.sampleRate;
    outBaseMs = ext.baseTimeMs + double(i0) * 1000.0 / ext.sampleRate;
    return true;
}

bool WaveformWidget::snapActiveCursorGroup(CursorSnapTarget target, QString *statusOut)
{
    if (statusOut) statusOut->clear();
    if (m_xyEnabled) {
        if (statusOut) *statusOut = QStringLiteral("XY 模式下暂不支持波形特征吸附");
        return false;
    }

    m_cursorState.normalize();
    CursorGroup &g = activeCursorGroupMutable();
    const int src = g.sourceA;
    QVector<double> vals;
    double baseMs = 0.0, rate = 0.0;
    if (!extractSourceSeriesForSnap(src, vals, baseMs, rate) || vals.size() < 3 || rate <= 0.0) {
        if (statusOut) *statusOut = QStringLiteral("%1 当前视窗无有效采样点").arg(cursorSourceLabel(src));
        return false;
    }

    const double dtMs = 1000.0 / rate;
    if (target == CursorSnapTarget::PeakValley) {
        int minIdx = 0, maxIdx = 0;
        for (int i = 1; i < vals.size(); ++i) {
            if (vals.at(i) < vals.at(minIdx)) minIdx = i;
            if (vals.at(i) > vals.at(maxIdx)) maxIdx = i;
        }
        g.mode = CursorTrack;
        g.enabled = true;
        g.timeAMs = baseMs + maxIdx * dtMs;
        g.timeBMs = baseMs + minIdx * dtMs;
        g.voltA = vals.at(maxIdx);
        g.voltB = vals.at(minIdx);
        g.timeInitialized = true;
        g.voltInitialized = true;
        syncCursorsOnViewChange();
        emit cursorModeChanged(g.mode);
        emit cursorStateChanged();
        if (!m_suppressSync) emit cursorDragged(1, cursorRatioX(1), cursorRatioY(1));
        update();
        if (statusOut)
            *statusOut = QStringLiteral("已吸附 %1 峰谷（%2 / %3）")
                .arg(cursorSourceLabel(src),
                     ScopeDsp::formatSiValue(vals.at(maxIdx), sourceUnit(src), 4),
                     ScopeDsp::formatSiValue(vals.at(minIdx), sourceUnit(src), 4));
        return true;
    }

    const ScopeMeasureResult meas = ScopeDsp::measureChannel(vals, rate);
    auto mm = std::minmax_element(vals.cbegin(), vals.cend());
    double vBase = (meas.valid && (meas.vTop - meas.vBase) > 1e-6) ? meas.vBase : *mm.first;
    double vTop = (meas.valid && (meas.vTop - meas.vBase) > 1e-6) ? meas.vTop : *mm.second;
    const double amp = vTop - vBase;
    if (amp <= 1e-6) {
        if (statusOut) *statusOut = QStringLiteral("%1 视窗波形过于平坦，无法吸附边沿").arg(cursorSourceLabel(src));
        return false;
    }

    const double v10 = vBase + 0.1 * amp;
    const double v50 = vBase + 0.5 * amp;
    const double v90 = vBase + 0.9 * amp;
    const bool rising = (target == CursorSnapTarget::Rising10_90);
    const double centerIdx = 0.5 * double(vals.size() - 1);

    auto interpCross = [&](int i, double thr) -> double {
        const double v0 = vals.at(i);
        const double v1 = vals.at(i + 1);
        const double dv = v1 - v0;
        if (std::fabs(dv) <= 1e-12) return double(i);
        return double(i) + qBound(0.0, (thr - v0) / dv, 1.0);
    };

    bool found = false;
    double bestDist = 1e18;
    double bestIdxA = 0.0, bestIdxB = 0.0;

    for (int k = 0; k < vals.size() - 1; ++k) {
        const bool midCross = rising
            ? (vals.at(k) <= v50 && vals.at(k + 1) >= v50 && vals.at(k + 1) > vals.at(k))
            : (vals.at(k) >= v50 && vals.at(k + 1) <= v50 && vals.at(k + 1) < vals.at(k));
        if (!midCross) continue;

        double idxStart = -1.0, idxEnd = -1.0;
        const double startThr = rising ? v10 : v90;
        const double endThr = rising ? v90 : v10;

        for (int a = k; a >= 0; --a) {
            const bool hit = rising ? (vals.at(a) <= startThr && vals.at(a + 1) >= startThr)
                                    : (vals.at(a) >= startThr && vals.at(a + 1) <= startThr);
            if (hit) { idxStart = interpCross(a, startThr); break; }
            if ((rising && vals.at(a) > vals.at(a + 1) + 0.15 * amp) ||
                (!rising && vals.at(a) < vals.at(a + 1) - 0.15 * amp))
                break;
        }
        for (int b = k; b < vals.size() - 1; ++b) {
            const bool hit = rising ? (vals.at(b) <= endThr && vals.at(b + 1) >= endThr)
                                    : (vals.at(b) >= endThr && vals.at(b + 1) <= endThr);
            if (hit) { idxEnd = interpCross(b, endThr); break; }
            if ((rising && vals.at(b + 1) < vals.at(b) - 0.15 * amp) ||
                (!rising && vals.at(b + 1) > vals.at(b) + 0.15 * amp))
                break;
        }
        if (idxStart >= 0.0 && idxEnd > idxStart) {
            const double dist = std::fabs(0.5 * (idxStart + idxEnd) - centerIdx);
            if (!found || dist < bestDist) {
                found = true;
                bestDist = dist;
                bestIdxA = idxStart;
                bestIdxB = idxEnd;
            }
        }
    }

    if (!found) {
        if (statusOut) *statusOut = QStringLiteral("%1 当前视窗未检测到完整 %2 边沿")
            .arg(cursorSourceLabel(src), rising ? QStringLiteral("10%-90% 上升") : QStringLiteral("90%-10% 下降"));
        return false;
    }

    g.mode = CursorTrack;
    g.enabled = true;
    g.timeAMs = baseMs + bestIdxA * dtMs;
    g.timeBMs = baseMs + bestIdxB * dtMs;
    g.voltA = rising ? v10 : v90;
    g.voltB = rising ? v90 : v10;
    g.timeInitialized = true;
    g.voltInitialized = true;
    syncCursorsOnViewChange();
    emit cursorModeChanged(g.mode);
    emit cursorStateChanged();
    if (!m_suppressSync) emit cursorDragged(1, cursorRatioX(1), cursorRatioY(1));
    update();
    if (statusOut) {
        const double edgeSec = (g.timeBMs - g.timeAMs) / 1000.0;
        *statusOut = QStringLiteral("已吸附 %1 %2（耗时 %3）")
            .arg(cursorSourceLabel(src),
                 rising ? QStringLiteral("上升沿 10%-90%") : QStringLiteral("下降沿 90%-10%"),
                 ScopeDsp::formatSiValue(edgeSec, QStringLiteral("s"), 4));
    }
    return true;
}

void WaveformWidget::setCursorGroupValueX(int groupIdx, int cursorId, double val)
{
    m_cursorState.normalize();
    if (groupIdx < 0 || groupIdx >= m_cursorState.groups.size()) return;
    CursorGroup &g = m_cursorState.groups[groupIdx];
    const QRect pr = mainPlotRect();
    ensureGroupInitialized(g, pr, groupIdx * 0.04);

    if (m_xyEnabled) {
        const QRect sq = xyPlotSquare(pr);
        const double oldVal = (cursorId == 1) ? g.xyXA : g.xyXB;
        const double delta = val - oldVal;
        if (cursorId == 1) {
            g.xyXA = val;
            if (g.linkDelta && g.xyInitialized) g.xyXB += delta;
        } else {
            g.xyXB = val;
            if (g.linkDelta && g.xyInitialized) g.xyXA += delta;
        }
        g.xyInitialized = true;
        if (sq.width() > 1) {
            g.screenRatioXA = (xyValueToX(m_xyChX, g.xyXA, sq) - sq.left()) / double(sq.width() - 1);
            g.screenRatioXB = (xyValueToX(m_xyChX, g.xyXB, sq) - sq.left()) / double(sq.width() - 1);
        }
    } else {
        const double oldVal = (cursorId == 1) ? g.timeAMs : g.timeBMs;
        const double delta = val - oldVal;
        if (cursorId == 1) {
            g.timeAMs = val;
            if (g.linkDelta && g.timeInitialized) g.timeBMs += delta;
        } else {
            g.timeBMs = val;
            if (g.linkDelta && g.timeInitialized) g.timeAMs += delta;
        }
        g.timeInitialized = true;
        if (g.showsX() && (cursorId == 1 || cursorId == 2))
            m_lastTouchedCursor = {g.id, cursorId};
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, false);
        const double winStartMs = winEndMs - winSpanMs;
        if (winSpanMs > 0.0) {
            g.screenRatioXA = (g.timeAMs - winStartMs) / winSpanMs;
            g.screenRatioXB = (g.timeBMs - winStartMs) / winSpanMs;
        }
        if (g.mode == CursorTrack) {
            if (cursorId == 1 || g.linkDelta) {
                double va = 0.0;
                if (sampleValueAtTimeMs(g.sourceA, g.timeAMs, &va)) g.voltA = va;
            }
            if (cursorId != 1 || g.linkDelta) {
                double vb = 0.0;
                if (sampleValueAtTimeMs(g.effectiveSourceB(), g.timeBMs, &vb)) g.voltB = vb;
            }
        }
    }
    if (groupIdx == m_cursorState.activeGroup) {
        notifyActiveCursorLegacySignals(groupIdx);
        if (!m_suppressSync) emit cursorDragged(cursorId, cursorRatioX(cursorId), -2.0);
    }
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setCursorGroupValueY(int groupIdx, int cursorId, double val)
{
    m_cursorState.normalize();
    if (groupIdx < 0 || groupIdx >= m_cursorState.groups.size()) return;
    CursorGroup &g = m_cursorState.groups[groupIdx];
    const QRect pr = mainPlotRect();
    ensureGroupInitialized(g, pr, groupIdx * 0.04);

    if (m_xyEnabled) {
        const QRect sq = xyPlotSquare(pr);
        const double oldVal = (cursorId == 1) ? g.xyYA : g.xyYB;
        const double delta = val - oldVal;
        if (cursorId == 1) {
            g.xyYA = val;
            if (g.linkDelta && g.xyInitialized) g.xyYB += delta;
        } else {
            g.xyYB = val;
            if (g.linkDelta && g.xyInitialized) g.xyYA += delta;
        }
        g.xyInitialized = true;
        if (sq.height() > 1) {
            g.screenRatioYA = (sq.center().y() - xyValueToY(m_xyChY, g.xyYA, sq)) / (double(sq.height()) / 2.0);
            g.screenRatioYB = (sq.center().y() - xyValueToY(m_xyChY, g.xyYB, sq)) / (double(sq.height()) / 2.0);
        }
    } else {
        if (g.mode == CursorTrack) return;
        const double oldVal = (cursorId == 1) ? g.voltA : g.voltB;
        const double delta = val - oldVal;
        if (cursorId == 1) {
            g.voltA = val;
            if (g.linkDelta && g.voltInitialized) g.voltB += delta;
        } else {
            g.voltB = val;
            if (g.linkDelta && g.voltInitialized) g.voltA += delta;
        }
        g.voltInitialized = true;
        if (pr.height() > 1) {
            const double yA = voltageToYForChannel(g.sourceA, g.voltA, pr);
            const double yB = voltageToYForChannel(g.effectiveSourceB(), g.voltB, pr);
            g.screenRatioYA = (pr.center().y() - yA) / (double(pr.height()) / 2.0);
            g.screenRatioYB = (pr.center().y() - yB) / (double(pr.height()) / 2.0);
        }
    }
    if (groupIdx == m_cursorState.activeGroup) {
        notifyActiveCursorLegacySignals(groupIdx);
        if (!m_suppressSync) emit cursorDragged(cursorId, -1.0, cursorRatioY(cursorId));
    }
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setCursorOverlayEnabled(bool enabled)
{
    if (m_cursorOverlayEnabled == enabled) return;
    m_cursorOverlayEnabled = enabled;
    if (!enabled) {
        m_cursorHits.clear();
        m_cursorCardRect = {};
        m_cursorCardHeaderRect = {};
        m_draggingCursorCard = false;
        m_activeCursorDragGroup = -1;
        m_draggingXCursor = 0;
        m_draggingYCursor = 0;
    }
    emit cursorStateChanged();
    update();
}

void WaveformWidget::setCursorMode(CursorMode mode)
{
    setCursorGroupMode(m_cursorState.activeGroup, mode);
}

void WaveformWidget::refreshCursorReadouts()
{
    syncCursorsOnViewChange();
    emit cursorStateChanged();
}

void WaveformWidget::moveCursorX(int cursorId, double ratio)
{
    const QRect pr = m_xyEnabled ? xyPlotSquare(mainPlotRect()) : mainPlotRect();
    if (!pr.isValid()) return;
    const double rClamped = qBound(0.0, ratio, 1.0);
    m_cursorState.normalize();
    CursorGroup &g = activeCursorGroupMutable();
    ensureGroupInitialized(g, mainPlotRect(), m_cursorState.activeGroup * 0.04);

    if (m_xyEnabled) {
        const double val = xToXyValue(m_xyChX, pr.left() + rClamped * qMax(1, pr.width() - 1), pr);
        if (cursorId == 1) { g.xyXA = val; g.screenRatioXA = rClamped; }
        else { g.xyXB = val; g.screenRatioXB = rClamped; }
        g.xyInitialized = true;
    } else {
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, false);
        const double tMs = (winEndMs - winSpanMs) + rClamped * winSpanMs;
        if (cursorId == 1) { g.timeAMs = tMs; g.screenRatioXA = rClamped; }
        else { g.timeBMs = tMs; g.screenRatioXB = rClamped; }
        g.timeInitialized = true;
        if (g.mode == CursorTrack) {
            double v = 0.0;
            const int s = (cursorId == 1) ? g.sourceA : g.effectiveSourceB();
            if (sampleValueAtTimeMs(s, tMs, &v)) {
                if (cursorId == 1) g.voltA = v; else g.voltB = v;
            }
        }
    }
    notifyCursorX(cursorId);
    if (!m_xyEnabled && g.showsX() && (cursorId == 1 || cursorId == 2))
        m_lastTouchedCursor = {g.id, cursorId};
    emit cursorStateChanged();
    if (!m_suppressSync)
        emit cursorDragged(cursorId, cursorRatioX(cursorId), -2.0);
    update();
}

void WaveformWidget::moveCursorY(int cursorId, double ratio)
{
    const QRect pr = m_xyEnabled ? xyPlotSquare(mainPlotRect()) : mainPlotRect();
    if (!pr.isValid()) return;
    const double rClamped = qBound(-1.0, ratio, 1.0);
    m_cursorState.normalize();
    CursorGroup &g = activeCursorGroupMutable();
    ensureGroupInitialized(g, mainPlotRect(), m_cursorState.activeGroup * 0.04);

    if (m_xyEnabled) {
        const double val = yToXyValue(m_xyChY, pr.center().y() - rClamped * pr.height() / 2.0, pr);
        if (cursorId == 1) { g.xyYA = val; g.screenRatioYA = rClamped; }
        else { g.xyYB = val; g.screenRatioYB = rClamped; }
        g.xyInitialized = true;
    } else {
        const int s = (cursorId == 1) ? g.sourceA : g.effectiveSourceB();
        const double val = pixelToVoltageForChannelF(s, pr.center().y() - rClamped * pr.height() / 2.0, pr);
        if (cursorId == 1) { g.voltA = val; g.screenRatioYA = rClamped; }
        else { g.voltB = val; g.screenRatioYB = rClamped; }
        g.voltInitialized = true;
    }
    notifyCursorY(cursorId);
    emit cursorStateChanged();
    if (!m_suppressSync)
        emit cursorDragged(cursorId, -1.0, cursorRatioY(cursorId));
    update();
}

void WaveformWidget::setCursorTimeUs(int cursorId, double timeUs)
{
    setCursorGroupValueX(m_cursorState.activeGroup, cursorId, m_xyEnabled ? timeUs : (timeUs / 1000.0));
}

void WaveformWidget::setCursorVoltage(int cursorId, double volts)
{
    setCursorGroupValueY(m_cursorState.activeGroup, cursorId, volts);
}

double WaveformWidget::cursorStartTimeUs() const
{
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    return (winEndMs - winSpanMs) * 1000.0;
}

void WaveformWidget::notifyCursorX(int id)
{
    const CursorGroup &g = activeCursorGroup();
    if (!g.showsX() && !m_xyEnabled) return;
    if (m_xyEnabled) {
        emit cursorXChanged(id, (id == 1) ? g.xyXA : g.xyXB);
        return;
    }
    const double tMs = (id == 1) ? g.timeAMs : g.timeBMs;
    emit cursorXChanged(id, tMs * 1000.0);
    if (g.mode == CursorTrack) {
        const int s = (id == 1) ? g.sourceA : g.effectiveSourceB();
        double v = 0.0;
        if (sampleValueAtTimeMs(s, tMs, &v))
            emit cursorYChanged(id, v);
        else
            emit cursorYChanged(id, std::numeric_limits<double>::quiet_NaN());
    }
}

void WaveformWidget::notifyCursorY(int id)
{
    const CursorGroup &g = activeCursorGroup();
    if (m_xyEnabled) {
        emit cursorYChanged(id, (id == 1) ? g.xyYA : g.xyYB);
        return;
    }
    emit cursorYChanged(id, (id == 1) ? g.voltA : g.voltB);
}

void WaveformWidget::notifyActiveCursorLegacySignals(int groupIdx)
{
    if (groupIdx != m_cursorState.activeGroup || groupIdx < 0 || groupIdx >= m_cursorState.groups.size())
        return;
    const CursorGroup &g = m_cursorState.groups.at(groupIdx);
    if (g.mode == CursorOff) return;
    if (g.showsX()) {
        notifyCursorX(1);
        notifyCursorX(2);
    }
    if (g.showsY()) {
        notifyCursorY(1);
        notifyCursorY(2);
    }
}

void WaveformWidget::mousePressEvent(QMouseEvent *event)
{
    emit activated(this);
    const QPoint pos = event->pos();
    const QRect pr = mainPlotRect();
    const QRect ov = overviewRect();

    if (event->button() == Qt::LeftButton && ov.isValid() && ov.contains(pos)) {
        m_draggingZoomOverview = true;
        updateOverviewZoomFromX(pos.x(), ov);
        return;
    }

    if (event->button() == Qt::LeftButton) {
        const int ch = baselineChannelAt(pos);
        if (ch >= 0) {
            setFocusChannel(ch);
            m_draggingBaselineCh = ch;
            m_baselineDragStartY = pos.y();
            m_baselineDragStartOff = effectiveVerticalOffset(ch);
            setCursor(Qt::SizeVerCursor);
            return;
        }
    }

    if (event->button() == Qt::LeftButton && !m_demoStartHitRect.isNull() && m_demoStartHitRect.contains(pos)) {
        emit activated(this);
        emit startDemoRequested();
        return;
    }

    if (event->button() == Qt::LeftButton && !m_addChannelHitRect.isNull() && m_addChannelHitRect.contains(pos)) {
        emit activated(this);
        emit addChannelBadgeClicked(QRect(mapToGlobal(m_addChannelHitRect.topLeft()), m_addChannelHitRect.size()));
        return;
    }

    if (event->button() == Qt::LeftButton && !m_tBadgeRect.isNull() && m_tBadgeRect.contains(pos)) {
        emit activated(this);
        emit triggerBadgePopupRequested(QRect(mapToGlobal(m_tBadgeRect.topLeft()), m_tBadgeRect.size()));
        return;
    }

    if (event->button() == Qt::LeftButton && !m_hBadgeRect.isNull() && m_hBadgeRect.contains(pos)) {
        emit activated(this);
        emit axisScaleBadgeClicked(this, false);
        return;
    }

    if (event->button() == Qt::LeftButton && !m_vBadgeRect.isNull() && m_vBadgeRect.contains(pos)) {
        emit activated(this);
        emit axisScaleBadgeClicked(this, true);
        return;
    }

    if (event->button() == Qt::LeftButton && !m_labelModeRect.isNull() && m_labelModeRect.contains(pos)) {
        cycleChannelLabelMode();
        emit activated(this);
        return;
    }

    if (event->button() == Qt::LeftButton || event->button() == Qt::RightButton) {
        for (const auto &hit : m_badgeHits) {
            if (hit.rect.contains(pos)) {
                if (m_recordReplay && m_replayRecord && hit.ch >= 0 && hit.ch < 32 &&
                    event->button() == Qt::LeftButton) {
                    const quint32 bit = (1u << hit.ch);
                    const quint32 availMask = m_replayRecord->info.channelMask;
                    const bool currentlyOn = (m_channelMask & bit) != 0;
                    const bool hasMultiple = (availMask & (availMask - 1u)) != 0;
                    if (!currentlyOn) {
                        setChannelMask(m_channelMask | bit);
                        setFocusChannel(hit.ch);
                    } else if (hasMultiple && (m_channelMask & ~bit) != 0) {
                        setChannelMask(m_channelMask & ~bit);
                    } else {
                        setFocusChannel(hit.ch);
                    }
                } else if (hit.ch >= 0 && hit.ch < 32) {
                    const bool wasFocused = (hit.ch == m_focusChannel);
                    setFocusChannel(hit.ch);
                    if (!m_recordReplay && (event->button() == Qt::RightButton || wasFocused)) {
                        const QRect globalBox(mapToGlobal(hit.rect.topLeft()), hit.rect.size());
                        emit channelBadgePopupRequested(hit.ch, globalBox);
                    }
                } else if (hit.ch >= 0) {
                    setFocusChannel(hit.ch);
                }
                emit activated(this);
                return;
            }
        }
    }

    if (event->button() == Qt::LeftButton) {
        for (const auto &sh : m_serialHits) {
            if (sh.rect.contains(pos)) {
                m_selectedSerialFrame = sh.frameIndex;
                emit activated(this);
                emit serialFrameClicked(sh.frameIndex);
                update();
                return;
            }
        }
        for (const auto &sp : m_spiHits) {
            if (sp.rect.contains(pos)) {
                m_selectedSpiWord = sp.wordIndex;
                emit activated(this);
                emit spiWordClicked(sp.wordIndex);
                update();
                return;
            }
        }
        for (const auto &bh : m_busHits) {
            if (bh.rect.contains(pos)) {
                m_selectedBusFrame = bh.frameIndex;
                emit activated(this);
                emit busFrameClicked(bh.frameIndex);
                update();
                return;
            }
        }
    }

    if (event->button() == Qt::LeftButton && !m_t0HitRect.isNull() && m_t0HitRect.contains(pos)) {
        emit activated(this);
        m_draggingT0 = true;
        m_t0DragStartX = pos.x();
        m_t0DragStartOffsetMs = m_timeOffsetMs;
        m_t0DragStartHPosMs = horizontalPositionMs();
        setCursor(Qt::SizeHorCursor);
        return;
    }

    if (event->button() == Qt::LeftButton &&
        event->modifiers().testFlag(Qt::ShiftModifier) && pr.contains(pos)) {
        m_selectingZoom = true;
        m_zoomStartPos = pos;
        m_zoomCurrentPos = pos;
        m_zoomStartTimeOffsetMs = m_timeOffsetMs;
        m_zoomStartVerticalOffsetV = m_verticalOffsetV;
        m_zoomStartTimeScaleMs = m_timeScaleMs;
        m_zoomStartVoltPerDiv = effectiveVerticalScale(m_focusChannel);
        setCursor(Qt::CrossCursor);
        update();
        return;
    }

    if (!pr.contains(pos) || (event->button() != Qt::LeftButton && event->button() != Qt::MiddleButton)) {
        QWidget::mousePressEvent(event);
        return;
    }
    const bool leftButton = event->button() == Qt::LeftButton;
    m_activeCursorDragGroup = -1;
    m_draggingXCursor = 0;
    m_draggingYCursor = 0;
    m_draggingCursorCard = false;

    if (leftButton && m_cursorState.showReadoutCard && !m_cursorCardRect.isNull() && m_cursorCardRect.contains(pos)) {
        if (m_cursorCardHeaderRect.contains(pos)) {
            m_draggingCursorCard = true;
            m_cardDragStartPos = pos;
            m_cardDragStartTopLeft = m_cursorCardRect.topLeft();
            setCursor(Qt::SizeAllCursor);
        }
        return;
    }

    if (leftButton && !m_cursorHits.isEmpty()) {
        auto hitPriority = [](CursorHitTarget::Kind k) -> int {
            switch (k) {
            case CursorHitTarget::OffscreenEdge: return 0;
            case CursorHitTarget::Intersect:     return 1;
            case CursorHitTarget::HandleX:       return 2;
            case CursorHitTarget::HandleY:       return 3;
            case CursorHitTarget::LineX:         return 4;
            case CursorHitTarget::LineY:         return 5;
            case CursorHitTarget::None:          return 99;
            }
            return 99;
        };
        const CursorHitTarget *bestHit = nullptr;
        for (const auto &h : m_cursorHits) {
            if (!h.rect.contains(pos)) continue;
            if (!bestHit) {
                bestHit = &h;
                continue;
            }
            const int pNew = hitPriority(h.kind);
            const int pBest = hitPriority(bestHit->kind);
            if (pNew < pBest ||
                (pNew == pBest && h.groupIdx == m_cursorState.activeGroup && bestHit->groupIdx != m_cursorState.activeGroup)) {
                bestHit = &h;
            }
        }
        if (bestHit) {
            if (bestHit->kind == CursorHitTarget::OffscreenEdge) {
                setActiveCursorGroupIndex(bestHit->groupIdx);
                m_selectedCursorId = bestHit->cursorId;
                pullActiveCursorsToView();
                return;
            }
            const int gi = bestHit->groupIdx;
            if (gi != m_cursorState.activeGroup) {
                m_cursorState.activeGroup = gi;
                m_trackChannel = activeCursorGroup().sourceA;
                emit cursorModeChanged(activeCursorGroup().mode);
            }
            m_activeCursorDragGroup = gi;
            m_selectedCursorId = bestHit->cursorId;
            const CursorGroup &g = m_cursorState.groups.at(gi);
            m_cursorDragStartPos = pos;
            m_dragStartXA = m_xyEnabled ? g.xyXA : g.timeAMs;
            m_dragStartXB = m_xyEnabled ? g.xyXB : g.timeBMs;
            m_dragStartYA = m_xyEnabled ? g.xyYA : g.voltA;
            m_dragStartYB = m_xyEnabled ? g.xyYB : g.voltB;
            if (bestHit->kind == CursorHitTarget::Intersect) {
                m_draggingXCursor = bestHit->cursorId;
                m_draggingYCursor = bestHit->cursorId;
                if (!m_xyEnabled) m_lastTouchedCursor = {g.id, bestHit->cursorId};
                setCursor(Qt::SizeAllCursor);
            } else if (bestHit->kind == CursorHitTarget::HandleX || bestHit->kind == CursorHitTarget::LineX) {
                m_draggingXCursor = bestHit->cursorId;
                if (!m_xyEnabled) m_lastTouchedCursor = {g.id, bestHit->cursorId};
                setCursor(Qt::SizeHorCursor);
            } else {
                m_draggingYCursor = bestHit->cursorId;
                setCursor(Qt::SizeVerCursor);
            }
            emit cursorStateChanged();
            update();
            return;
        }
    }

    if (leftButton && !m_xyEnabled && m_triggerLevelEditable && qAbs(pos.y() - trigLevelToY(m_trigLevelV)) <= 6) {
        m_draggingTrigLevel = true;
        m_trigDragStartY = pos.y();
        m_trigDragStartV = m_trigLevelV;
        setCursor(Qt::SizeVerCursor);
        return;
    }

    // 空白区域左键或中键始终支持直接平移波形，不再抢占瞬移光标
    m_draggingPan = true;
    m_panStartPos = pos;
    m_panStartTimeOffsetMs = m_timeOffsetMs;
    m_panStartZoomCenterRatio = m_zoomCenterRatio;
    {
        double panEndMs = 0.0, panSpanMs = 0.0;
        effectiveWindowBounds(panEndMs, panSpanMs, false);
        m_panStartZoomCenterMs = panEndMs - 0.5 * panSpanMs;
    }
    m_panStartVerticalOffsetV = hasIndependentVerticalPosition(m_focusChannel)
        ? effectiveVerticalOffset(m_focusChannel) : m_verticalOffsetV;
    setCursor(Qt::ClosedHandCursor);
}

void WaveformWidget::mouseMoveEvent(QMouseEvent *event)
{
    const QPoint pos = event->pos();
    const QRect pr = mainPlotRect();
    const QRect ov = overviewRect();

    if (m_draggingCursorCard && (event->buttons() & Qt::LeftButton) && pr.isValid()) {
        const QPoint delta = pos - m_cardDragStartPos;
        const int availW = qMax(1, pr.width() - m_cursorCardRect.width());
        const int availH = qMax(1, pr.height() - m_cursorCardRect.height());
        const double nx = qBound(0.0, (m_cardDragStartTopLeft.x() + delta.x() - pr.left()) / double(availW), 1.0);
        const double ny = qBound(0.0, (m_cardDragStartTopLeft.y() + delta.y() - pr.top()) / double(availH), 1.0);
        m_cursorState.cardNormPos = QPointF(nx, ny);
        update();
        return;
    }

    if (m_draggingZoomOverview && (event->buttons() & Qt::LeftButton) && ov.isValid()) {
        updateOverviewZoomFromX(pos.x(), ov);
        return;
    }

    if (m_draggingBaselineCh >= 0 && (event->buttons() & Qt::LeftButton) && m_model) {
        const double vdiv = effectiveVerticalScale(m_draggingBaselineCh);
        const double deltaV = double(m_baselineDragStartY - pos.y()) * 8.0 * vdiv / qMax(1, pr.height());
        const double newOff = qRound((m_baselineDragStartOff + deltaV) * 1000.0) / 1000.0;
        setTraceVerticalOffset(m_draggingBaselineCh, newOff);
        refreshCursorReadouts();
        update();
        return;
    }

    if (m_draggingT0 && (event->buttons() & Qt::LeftButton) && pr.width() > 1) {
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, false);
        const double deltaMs = double(pos.x() - m_t0DragStartX) / double(pr.width() - 1) * winSpanMs;
        // 锚定相对 T0 的绝对视窗中心时间，避免拖拽中途新捕获到达导致 dataRightEdgeMs 变化而漂移
        setHorizontalPositionMs(m_t0DragStartHPosMs - deltaMs);
        return;
    }

    if (m_selectingZoom && (event->buttons() & Qt::LeftButton)) {
        m_zoomCurrentPos = pos;
        update();
        return;
    }
    if (m_draggingPan && (event->buttons() & (Qt::LeftButton | Qt::MiddleButton))) {
        panTo(pos);
        return;
    }

    if (m_draggingTrigLevel && (event->buttons() & Qt::LeftButton)) {
        const int trigCh = (m_model && m_model->trigSource() >= 0) ? m_model->trigSource() : m_focusChannel;
        const double trigScale = effectiveVerticalScale(trigCh);
        const double change = (m_trigDragStartY - pos.y()) * 8.0 * trigScale / qMax(1, pr.height());
        const double v = qBound(-1000000.0, qRound((m_trigDragStartV + change) * 1000.0) / 1000.0, 1000000.0);
        if (!qFuzzyCompare(v + 1.0, m_trigLevelV + 1.0)) {
            m_trigLevelV = v;
            update();
            emit trigLevelDragged(v);
        }
        return;
    }

    if (!(event->buttons() & Qt::LeftButton)) {
        bool onDecodeHit = false;
        for (const auto &sh : m_serialHits) {
            if (sh.rect.contains(pos)) {
                onDecodeHit = true;
                const QString tip = serialTooltipText(sh.frameIndex);
                if (!tip.isEmpty())
                    QToolTip::showText(event->globalPos(), tip, this, sh.rect);
                break;
            }
        }
        if (!onDecodeHit) {
            for (const auto &sp : m_spiHits) {
                if (sp.rect.contains(pos)) {
                    onDecodeHit = true;
                    const QString tip = spiTooltipText(sp.wordIndex);
                    if (!tip.isEmpty())
                        QToolTip::showText(event->globalPos(), tip, this, sp.rect);
                    break;
                }
            }
        }
        if (!onDecodeHit) {
            for (const auto &bh : m_busHits) {
                if (bh.rect.contains(pos)) {
                    onDecodeHit = true;
                    const QString tip = busTooltipText(bh.frameIndex);
                    if (!tip.isEmpty())
                        QToolTip::showText(event->globalPos(), tip, this, bh.rect);
                    break;
                }
            }
        }
        if (!onDecodeHit) QToolTip::hideText();

        bool onCardHeader = !m_cursorCardHeaderRect.isNull() && m_cursorCardHeaderRect.contains(pos);
        CursorHitTarget::Kind hoverKind = CursorHitTarget::None;
        for (const auto &h : m_cursorHits) {
            if (!h.rect.contains(pos)) continue;
            if (hoverKind == CursorHitTarget::None || int(h.kind) < int(hoverKind))
                hoverKind = h.kind;
        }
        const bool onTrigger = !m_xyEnabled && m_triggerLevelEditable && qAbs(pos.y() - trigLevelToY(m_trigLevelV)) <= 6;
        const bool onT0 = !m_xyEnabled && !m_t0HitRect.isNull() && m_t0HitRect.contains(pos);
        const bool onBaseline = baselineChannelAt(pos) >= 0;
        bool onBadge = false;
        for (const auto &hit : m_badgeHits)
            if (hit.rect.contains(pos)) { onBadge = true; break; }
        const bool onHBadge = !m_hBadgeRect.isNull() && m_hBadgeRect.contains(pos);
        const bool onVBadge = !m_vBadgeRect.isNull() && m_vBadgeRect.contains(pos);
        const bool onHeaderBadge = (!m_tBadgeRect.isNull() && m_tBadgeRect.contains(pos)) ||
                                   onHBadge || onVBadge;
        const bool onLabelMode = !m_labelModeRect.isNull() && m_labelModeRect.contains(pos);
        if (onHBadge != m_hoverHBadge) {
            m_hoverHBadge = onHBadge;
            if (!m_hBadgeRect.isNull()) update(m_hBadgeRect.adjusted(-2, -2, 2, 2));
        }
        if (onVBadge != m_hoverVBadge) {
            m_hoverVBadge = onVBadge;
            if (!m_vBadgeRect.isNull()) update(m_vBadgeRect.adjusted(-2, -2, 2, 2));
        }
        if (onLabelMode != m_hoverLabelMode) {
            m_hoverLabelMode = onLabelMode;
            if (!m_labelModeRect.isNull())
                update(m_labelModeRect.adjusted(-2, -2, 2, 2));
        }
        Qt::CursorShape shape = Qt::ArrowCursor;
        if (onDecodeHit || onBadge || onHeaderBadge || onLabelMode || hoverKind == CursorHitTarget::OffscreenEdge) shape = Qt::PointingHandCursor;
        else if (onCardHeader) shape = Qt::OpenHandCursor;
        else if (hoverKind == CursorHitTarget::Intersect) shape = Qt::SizeAllCursor;
        else if (hoverKind == CursorHitTarget::HandleX || hoverKind == CursorHitTarget::LineX || onT0) shape = Qt::SizeHorCursor;
        else if (hoverKind == CursorHitTarget::HandleY || hoverKind == CursorHitTarget::LineY || onBaseline || onTrigger) shape = Qt::SizeVerCursor;
        setCursor(shape);
        return;
    }

    if (m_activeCursorDragGroup < 0 || m_activeCursorDragGroup >= m_cursorState.groups.size())
        return;
    if (!m_draggingXCursor && !m_draggingYCursor)
        return;

    CursorGroup &g = m_cursorState.groups[m_activeCursorDragGroup];
    if (g.mode == CursorOff) return;
    const bool linked = g.linkDelta || event->modifiers().testFlag(Qt::AltModifier);
    const QRect area = m_xyEnabled ? xyPlotSquare(pr) : pr;
    const QPoint delta = pos - m_cursorDragStartPos;

    if (m_xyEnabled) {
        if (m_draggingXCursor && area.width() > 0) {
            const double scaleX = effectiveVerticalScale(m_xyChX);
            const double dvX = double(delta.x()) * (8.0 * scaleX / double(area.width()));
            const double minX = xToXyValue(m_xyChX, area.left(), area);
            const double maxX = xToXyValue(m_xyChX, area.right(), area);
            if (linked) {
                g.xyXA = m_dragStartXA + dvX;
                g.xyXB = m_dragStartXB + dvX;
            } else if (m_draggingXCursor == 1) {
                g.xyXA = qBound(minX, m_dragStartXA + dvX, maxX);
            } else {
                g.xyXB = qBound(minX, m_dragStartXB + dvX, maxX);
            }
            g.xyInitialized = true;
            g.screenRatioXA = (xyValueToX(m_xyChX, g.xyXA, area) - area.left()) / double(qMax(1, area.width() - 1));
            g.screenRatioXB = (xyValueToX(m_xyChX, g.xyXB, area) - area.left()) / double(qMax(1, area.width() - 1));
        }
        if (m_draggingYCursor && area.height() > 0) {
            const double scaleY = effectiveVerticalScale(m_xyChY);
            const double dvY = -double(delta.y()) * (8.0 * scaleY / double(area.height()));
            const double maxY = yToXyValue(m_xyChY, area.top(), area);
            const double minY = yToXyValue(m_xyChY, area.bottom(), area);
            if (linked) {
                g.xyYA = m_dragStartYA + dvY;
                g.xyYB = m_dragStartYB + dvY;
            } else if (m_draggingYCursor == 1) {
                g.xyYA = qBound(minY, m_dragStartYA + dvY, maxY);
            } else {
                g.xyYB = qBound(minY, m_dragStartYB + dvY, maxY);
            }
            g.xyInitialized = true;
            g.screenRatioYA = (area.center().y() - xyValueToY(m_xyChY, g.xyYA, area)) / (double(area.height()) / 2.0);
            g.screenRatioYB = (area.center().y() - xyValueToY(m_xyChY, g.xyYB, area)) / (double(area.height()) / 2.0);
        }
    } else {
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, false);
        const double winStartMs = winEndMs - winSpanMs;
        if (m_draggingXCursor && area.width() > 1 && winSpanMs > 0.0) {
            const double dtMs = double(delta.x()) / double(area.width() - 1) * winSpanMs;
            if (linked) {
                g.timeAMs = m_dragStartXA + dtMs;
                g.timeBMs = m_dragStartXB + dtMs;
            } else if (m_draggingXCursor == 1) {
                g.timeAMs = qBound(winStartMs, m_dragStartXA + dtMs, winEndMs);
            } else {
                g.timeBMs = qBound(winStartMs, m_dragStartXB + dtMs, winEndMs);
            }
            g.timeInitialized = true;
            g.screenRatioXA = (g.timeAMs - winStartMs) / winSpanMs;
            g.screenRatioXB = (g.timeBMs - winStartMs) / winSpanMs;
            if (g.mode == CursorTrack) {
                double v = 0.0;
                if (sampleValueAtTimeMs(g.sourceA, g.timeAMs, &v)) g.voltA = v;
                if (sampleValueAtTimeMs(g.effectiveSourceB(), g.timeBMs, &v)) g.voltB = v;
            }
        }
        if (m_draggingYCursor && area.height() > 0 && g.mode != CursorTrack) {
            const int srcA = g.sourceA;
            const int srcB = g.effectiveSourceB();
            const double dvA = -double(delta.y()) * (8.0 * effectiveVerticalScale(srcA) / double(area.height()));
            const double dvB = -double(delta.y()) * (8.0 * effectiveVerticalScale(srcB) / double(area.height()));
            if (linked) {
                g.voltA = m_dragStartYA + dvA;
                g.voltB = m_dragStartYB + dvB;
            } else if (m_draggingYCursor == 1) {
                const double hi = pixelToVoltageForChannelF(srcA, area.top(), area);
                const double lo = pixelToVoltageForChannelF(srcA, area.bottom(), area);
                g.voltA = qBound(lo, m_dragStartYA + dvA, hi);
            } else {
                const double hi = pixelToVoltageForChannelF(srcB, area.top(), area);
                const double lo = pixelToVoltageForChannelF(srcB, area.bottom(), area);
                g.voltB = qBound(lo, m_dragStartYB + dvB, hi);
            }
            g.voltInitialized = true;
            g.screenRatioYA = (area.center().y() - voltageToYForChannel(srcA, g.voltA, area)) / (double(area.height()) / 2.0);
            g.screenRatioYB = (area.center().y() - voltageToYForChannel(srcB, g.voltB, area)) / (double(area.height()) / 2.0);
        }
    }

    if (m_draggingXCursor) notifyCursorX(m_draggingXCursor);
    if (m_draggingYCursor) notifyCursorY(m_draggingYCursor);
    emit cursorStateChanged();
    if (!m_suppressSync && m_activeCursorDragGroup == m_cursorState.activeGroup) {
        const int cid = m_draggingXCursor ? m_draggingXCursor : m_draggingYCursor;
        const double rx = m_draggingXCursor ? cursorRatioX(cid) : -1.0;
        const double ry = m_draggingYCursor ? cursorRatioY(cid) : -2.0;
        emit cursorDragged(cid, rx, ry);
    }
    update();
}

void WaveformWidget::mouseReleaseEvent(QMouseEvent *event)
{
    const bool wasT0Drag = (event->button() == Qt::LeftButton && m_draggingT0);
    const bool wasHorizDrag =
        wasT0Drag ||
        (event->button() == Qt::LeftButton && m_draggingPan) ||
        (event->button() == Qt::MiddleButton && m_draggingPan);
    const double startOff = m_panStartTimeOffsetMs;
    const double startHPos = m_t0DragStartHPosMs;
    if (event->button() == Qt::LeftButton) {
        if (m_selectingZoom) {
            m_selectingZoom = false;
            zoomToSelection(QRect(m_zoomStartPos, event->pos()).normalized());
            update();
        }
        m_draggingZoomOverview = false;
        m_draggingCursorCard = false;
        m_activeCursorDragGroup = -1;
        m_draggingBaselineCh = -1;
        m_draggingT0 = false;
        m_draggingPan = false;
        m_draggingTrigLevel = false;
        m_draggingXCursor = 0;
        m_draggingYCursor = 0;
        setCursor(Qt::ArrowCursor);
    }
    if (event->button() == Qt::MiddleButton) {
        m_draggingPan = false;
        setCursor(Qt::ArrowCursor);
    }
    const bool moved = wasT0Drag
        ? (std::fabs(m_desiredHPosMs - startHPos) > 1e-9 || std::fabs(horizontalPositionMs() - startHPos) > 1e-9)
        : (std::fabs(m_timeOffsetMs - startOff) > 1e-9);
    if (wasHorizDrag && moved)
        emit userHorizontalPanFinished();
}

void WaveformWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && !m_labelModeRect.isNull() && m_labelModeRect.contains(event->pos())) {
        cycleChannelLabelMode();
        emit activated(this);
        return;
    }
    if (event->button() == Qt::LeftButton &&
        ((!m_hBadgeRect.isNull() && m_hBadgeRect.contains(event->pos())) ||
         (!m_vBadgeRect.isNull() && m_vBadgeRect.contains(event->pos())) ||
         (!m_tBadgeRect.isNull() && m_tBadgeRect.contains(event->pos())))) {
        return;
    }
    if (event->button() == Qt::LeftButton && event->pos().y() < plotRect().top()) {
        emit titleDoubleClicked(this);
        return;
    }
    if (event->button() == Qt::LeftButton) {
        for (const auto &hit : m_badgeHits) {
            if (hit.rect.contains(event->pos())) {
                if (hit.ch >= 0) {
                    setFocusChannel(hit.ch);
                    emit channelBadgeDoubleClicked(hit.ch);
                }
                return;
            }
        }
    }
    if (event->button() == Qt::LeftButton && !m_t0HitRect.isNull() && m_t0HitRect.contains(event->pos())) {
        resetHorizontalPositionToReference();
        emit t0ResetRequested();
        return;
    }
    if (event->button() == Qt::LeftButton) {
        const int ch = baselineChannelAt(event->pos());
        if (ch >= 0) {
            setTraceVerticalOffset(ch, 0.0);
            return;
        }
    }
    if (event->button() == Qt::LeftButton && plotRect().contains(event->pos())) {
        resetHorizontalPositionToReference();
        emit t0ResetRequested();
        if (hasIndependentVerticalPosition(m_focusChannel))
            setTraceVerticalOffset(m_focusChannel, 0.0);
        else
            setVerticalOffsetV(0.0);
        setCursor(Qt::ArrowCursor);
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void WaveformWidget::leaveEvent(QEvent *event)
{
    if (m_hoverLabelMode || m_hoverHBadge || m_hoverVBadge) {
        m_hoverLabelMode = false;
        m_hoverHBadge = false;
        m_hoverVBadge = false;
        update(QRect(0, 0, width(), 30));
    }
    QWidget::leaveEvent(event);
}

void WaveformWidget::keyPressEvent(QKeyEvent *event)
{
    m_cursorState.normalize();
    CursorGroup &g = activeCursorGroupMutable();
    if (!m_cursorOverlayEnabled || !g.enabled || g.mode == CursorOff) {
        QWidget::keyPressEvent(event);
        return;
    }
    if (event->key() == Qt::Key_Tab) {
        m_selectedCursorId = (m_selectedCursorId == 1) ? 2 : 1;
        if (!m_xyEnabled && activeCursorGroup().showsX()) {
            m_lastTouchedCursor = {activeCursorGroup().id, m_selectedCursorId};
            emit cursorStateChanged();
        }
        event->accept();
        return;
    }
    int dxPx = 0, dyPx = 0;
    const int step = event->modifiers().testFlag(Qt::ShiftModifier) ? 10 : 1;
    switch (event->key()) {
    case Qt::Key_Left:  dxPx = -step; break;
    case Qt::Key_Right: dxPx = step; break;
    case Qt::Key_Up:    dyPx = -step; break;
    case Qt::Key_Down:  dyPx = step; break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    const QRect pr = mainPlotRect();
    const QRect area = m_xyEnabled ? xyPlotSquare(pr) : pr;
    const bool linked = g.linkDelta || event->modifiers().testFlag(Qt::AltModifier);
    bool changed = false;

    if (dxPx != 0 && g.showsX() && area.width() > 1) {
        if (m_xyEnabled) {
            const double dvX = double(dxPx) * (8.0 * effectiveVerticalScale(m_xyChX) / double(area.width()));
            if (linked) { g.xyXA += dvX; g.xyXB += dvX; }
            else if (m_selectedCursorId == 1) g.xyXA += dvX;
            else g.xyXB += dvX;
            g.xyInitialized = true;
        } else {
            double winEndMs = 0.0, winSpanMs = 0.0;
            effectiveWindowBounds(winEndMs, winSpanMs, false);
            const double dtMs = double(dxPx) / double(area.width() - 1) * winSpanMs;
            if (linked) { g.timeAMs += dtMs; g.timeBMs += dtMs; }
            else if (m_selectedCursorId == 1) g.timeAMs += dtMs;
            else g.timeBMs += dtMs;
            g.timeInitialized = true;
            if (!linked) m_lastTouchedCursor = {g.id, (m_selectedCursorId == 2) ? 2 : 1};
            if (g.mode == CursorTrack) {
                double v = 0.0;
                if (sampleValueAtTimeMs(g.sourceA, g.timeAMs, &v)) g.voltA = v;
                if (sampleValueAtTimeMs(g.effectiveSourceB(), g.timeBMs, &v)) g.voltB = v;
            }
        }
        changed = true;
    }
    if (dyPx != 0 && g.showsY() && area.height() > 0) {
        if (m_xyEnabled) {
            const double dvY = -double(dyPx) * (8.0 * effectiveVerticalScale(m_xyChY) / double(area.height()));
            if (linked) { g.xyYA += dvY; g.xyYB += dvY; }
            else if (m_selectedCursorId == 1) g.xyYA += dvY;
            else g.xyYB += dvY;
            g.xyInitialized = true;
        } else {
            const int srcA = g.sourceA;
            const int srcB = g.effectiveSourceB();
            const double dvA = -double(dyPx) * (8.0 * effectiveVerticalScale(srcA) / double(area.height()));
            const double dvB = -double(dyPx) * (8.0 * effectiveVerticalScale(srcB) / double(area.height()));
            if (linked) { g.voltA += dvA; g.voltB += dvB; }
            else if (m_selectedCursorId == 1) g.voltA += dvA;
            else g.voltB += dvB;
            g.voltInitialized = true;
        }
        changed = true;
    }

    if (changed) {
        syncCursorsOnViewChange();
        emit cursorStateChanged();
        if (!m_suppressSync) {
            emit cursorDragged(m_selectedCursorId,
                               dxPx != 0 ? cursorRatioX(m_selectedCursorId) : -1.0,
                               dyPx != 0 ? cursorRatioY(m_selectedCursorId) : -2.0);
        }
        update();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void WaveformWidget::wheelEvent(QWheelEvent *event)
{
    const QPoint pos = event->pos();
    const QRect pr = mainPlotRect();
    const QRect ov = overviewRect();
    if (event->angleDelta().y() == 0) {
        QWidget::wheelEvent(event);
        return;
    }

    const double steps = event->angleDelta().y() / 120.0;
    const double factor = std::pow(1.2, -steps);

    // 1) 在顶部 H 胶囊上滚轮：直接调水平时基
    if (!m_hBadgeRect.isNull() && m_hBadgeRect.contains(pos)) {
        emit activated(this);
        setTimeScaleMs(m_timeScaleMs * factor);
        event->accept();
        return;
    }

    // 1b) 在顶部 V 共轴胶囊上滚轮：直接调共轴 V/div（Shift+滚轮调垂直偏置）
    if (!m_vBadgeRect.isNull() && m_vBadgeRect.contains(pos) && !m_perChannelVertical) {
        emit activated(this);
        if (event->modifiers().testFlag(Qt::ShiftModifier)) {
            setVerticalOffsetV(m_verticalOffsetV - steps * 0.25 * m_voltPerDiv);
        } else {
            setVerticalScale(qBound(0.001, m_voltPerDiv * factor, 1000000.0));
        }
        event->accept();
        return;
    }

    // 2) 在底部通道芯片上滚轮：直接调该通道 V/div（Shift+滚轮调垂直偏置）
    for (const auto &hit : m_badgeHits) {
        if (!hit.rect.contains(pos) || hit.ch < 0) continue;
        emit activated(this);
        if (hit.ch < (m_model ? m_model->numChannels() : 0) || hit.ch == WaveformModel::kMathChannelIndex) {
            setFocusChannel(hit.ch);
            if (event->modifiers().testFlag(Qt::ShiftModifier)) {
                const double vdiv = effectiveVerticalScale(hit.ch);
                const double newOff = effectiveVerticalOffset(hit.ch) + steps * 0.25 * vdiv;
                if (hasIndependentVerticalPosition(hit.ch))
                    setTraceVerticalOffset(hit.ch, newOff);
                else
                    setVerticalOffsetV(newOff);
            } else if (m_perChannelVertical && m_model && hit.ch == WaveformModel::kMathChannelIndex &&
                       m_model->mathConfig().enabled) {
                auto cfg = m_model->mathConfig();
                cfg.scalePerDiv = qBound(0.001, cfg.scalePerDiv * factor, 10000.0);
                m_model->setMathConfig(cfg);
            } else if (hasIndependentVerticalPosition(hit.ch)) {
                const double curScale = effectiveVerticalScale(hit.ch);
                const double newScale = qBound(0.001, curScale * factor, 1000000.0);
                m_model->setChannelDisplayScale(hit.ch, newScale);
                m_voltPerDiv = newScale;
                refreshCursorReadouts();
                emitViewChanged();
                update();
            } else {
                setVerticalScale(qBound(0.001, m_voltPerDiv * factor, 1000000.0));
            }
            event->accept();
            return;
        }
    }

    const bool inPlot = plotRect().contains(pos);
    if (!inPlot) {
        QWidget::wheelEvent(event);
        return;
    }

    emit activated(this);
    if (event->modifiers().testFlag(Qt::ControlModifier)) {
        if (m_perChannelVertical && m_model && m_focusChannel == WaveformModel::kMathChannelIndex &&
            m_model->mathConfig().enabled) {
            auto cfg = m_model->mathConfig();
            cfg.scalePerDiv = qBound(0.001, cfg.scalePerDiv * factor, 10000.0);
            m_model->setMathConfig(cfg);
        } else if (hasIndependentVerticalPosition(m_focusChannel)) {
            const double curScale = effectiveVerticalScale(m_focusChannel);
            const double newScale = qBound(0.001, curScale * factor, 1000000.0);
            m_model->setChannelDisplayScale(m_focusChannel, newScale);
            m_voltPerDiv = newScale;
            refreshCursorReadouts();
            emitViewChanged();
            update();
        } else {
            const double yRatio = pr.center().y() - pos.y();
            const double anchorV = m_verticalOffsetV + yRatio * 8.0 * m_voltPerDiv / qMax(1, pr.height());
            const double newScale = qBound(0.001, m_voltPerDiv * factor, 1000000.0);
            const double newOffset = anchorV - yRatio * 8.0 * newScale / qMax(1, pr.height());
            setVerticalScale(newScale);
            setVerticalOffsetV(newOffset);
        }
    } else if (m_zoomEnabled && pr.contains(pos) && !(ov.isValid() && ov.contains(pos))) {
        const double cursorRatio = qBound(0.0, double(pos.x() - pr.left()) / qMax(1, pr.width()), 1.0);
        const double oldSpan = 1.0 / qMax(1.0, m_zoomFactor);
        const double oldLeft = m_zoomCenterRatio - 0.5 * oldSpan;
        const double anchorOverview = oldLeft + cursorRatio * oldSpan;
        const double newFactor = qBound(2.0, m_zoomFactor / factor, 500.0);
        const double newHalf = 0.5 / newFactor;
        m_zoomFactor = newFactor;
        m_zoomCenterRatio = qBound(newHalf, anchorOverview + (0.5 - cursorRatio) / newFactor, 1.0 - newHalf);
        invalidateTraceCache();
        emit zoomStateChanged(m_zoomEnabled, m_zoomFactor);
        refreshCursorReadouts();
        update();
    } else if (!m_recordReplay && m_model && m_model->isRunning()) {
        setTimeScaleMs(m_timeScaleMs * factor);
    } else {
        const double xRatio = double(pos.x() - pr.left()) / qMax(1, pr.width());
        zoomTimeScale(m_timeScaleMs * factor, xRatio);
    }
    event->accept();
}

void WaveformWidget::updateOverviewZoomFromX(int xPixel, const QRect &ov)
{
    if (!ov.isValid()) return;
    const double halfRatio = 0.5 / qMax(1.0, m_zoomFactor);
    double ratio = qBound(halfRatio, double(xPixel - ov.left()) / qMax(1, ov.width()), 1.0 - halfRatio);
    const double dur = timelineDurationMs();
    if (dur > 0.0) {
        const double fullEnd = visibleEndMs();
        const double fullSpan = 10.0 * m_timeScaleMs;
        const double fullStart = fullEnd - fullSpan;
        const double dataEnd = dataRightEdgeMs();
        const double capStart = dataEnd - dur;
        const double centerMs = qBound(capStart, fullStart + ratio * fullSpan, dataEnd);
        ratio = qBound(halfRatio, (centerMs - fullStart) / qMax(1e-9, fullSpan), 1.0 - halfRatio);
    }
    m_zoomCenterRatio = ratio;
    invalidateTraceCache();
    refreshCursorReadouts();
    emit zoomStateChanged(m_zoomEnabled, m_zoomFactor);
    update();
}

void WaveformWidget::panTo(const QPoint &pos)
{
    const QRect pr = mainPlotRect();
    if (pr.width() <= 0 || pr.height() <= 0) return;
    const QPoint delta = pos - m_panStartPos;
    if (m_zoomEnabled && m_zoomFactor > 1.0) {
        const double fullSpanMs = 10.0 * m_timeScaleMs;
        const double zoomedSpan = fullSpanMs / m_zoomFactor;
        const double halfZoom = 0.5 * zoomedSpan;
        const double deltaMs = -double(delta.x()) / double(pr.width()) * zoomedSpan;
        double targetCenterMs = m_panStartZoomCenterMs + deltaMs;
        const double dur = timelineDurationMs();
        const double dataEnd = dataRightEdgeMs();
        if (dur > 0.0)
            targetCenterMs = qBound(dataEnd - dur, targetCenterMs, dataEnd);

        double fullEndMs = dataEnd - m_timeOffsetMs;
        double fullStartMs = fullEndMs - fullSpanMs;
        double newOffsetMs = m_timeOffsetMs;
        if (targetCenterMs - halfZoom < fullStartMs) {
            const double wantStart = (dur >= fullSpanMs)
                ? qMax(dataEnd - dur, targetCenterMs - halfZoom)
                : (targetCenterMs - halfZoom);
            newOffsetMs = boundedTimeOffset(dataEnd - (wantStart + fullSpanMs));
        } else if (targetCenterMs + halfZoom > fullEndMs) {
            const double wantEnd = (dur >= fullSpanMs)
                ? qMin(dataEnd, targetCenterMs + halfZoom)
                : (targetCenterMs + halfZoom);
            newOffsetMs = boundedTimeOffset(dataEnd - wantEnd);
        }

        const bool offsetMoved = std::fabs(newOffsetMs - m_timeOffsetMs) > 1e-9;
        if (offsetMoved) {
            m_timeOffsetMs = newOffsetMs;
            m_desiredHPosMs = horizontalPositionMs();
        }
        fullEndMs = dataEnd - m_timeOffsetMs;
        fullStartMs = fullEndMs - fullSpanMs;
        const double halfRatio = 0.5 / m_zoomFactor;
        m_zoomCenterRatio = qBound(halfRatio, (targetCenterMs - fullStartMs) / qMax(1e-9, fullSpanMs), 1.0 - halfRatio);
        invalidateTraceCache();
        refreshCursorReadouts();
        update();
        if (offsetMoved) emitViewChanged();
        else emit zoomStateChanged(m_zoomEnabled, m_zoomFactor);
    } else {
        double winEndMs = 0.0, winSpanMs = 0.0;
        effectiveWindowBounds(winEndMs, winSpanMs, false);
        const double newOffset = m_panStartTimeOffsetMs +
            double(delta.x()) / pr.width() * winSpanMs;
        setTimeOffsetMs(newOffset);
    }
    if (hasIndependentVerticalPosition(m_focusChannel)) {
        const double vdiv = effectiveVerticalScale(m_focusChannel);
        const double dv = -double(delta.y()) / pr.height() * 8.0 * vdiv;
        setTraceVerticalOffset(m_focusChannel, m_panStartVerticalOffsetV + dv);
    } else {
        const double newVoltage = m_panStartVerticalOffsetV +
            double(delta.y()) / pr.height() * 8.0 * m_voltPerDiv;
        setVerticalOffsetV(newVoltage);
    }
}

void WaveformWidget::zoomToSelection(const QRect &selection)
{
    const QRect pr = mainPlotRect();
    const QRect area = selection.intersected(pr);
    if (area.width() < 20 || area.height() < 20 || pr.width() <= 0 || pr.height() <= 0) return;

    const double oldSpan = 10.0 * m_zoomStartTimeScaleMs;
    const double selectedSpan = oldSpan * area.width() / pr.width();
    const double centerRatio = double(area.center().x() - pr.left()) / pr.width();
    const double anchorAge = m_zoomStartTimeOffsetMs + (1.0 - centerRatio) * oldSpan;
    const double newOffset = anchorAge - selectedSpan / 2.0;
    const double newTimeScale = selectedSpan / 10.0;

    setTimeScaleMs(newTimeScale);
    setTimeOffsetMs(newOffset);

    if (m_perChannelVertical && m_model && m_focusChannel >= 0 && m_focusChannel < m_model->numChannels()) {
        const double newVoltScale = m_zoomStartVoltPerDiv * area.height() / pr.height();
        const double centerV = pixelToVoltageForChannel(m_focusChannel, area.center().y(), pr);
        m_model->setChannelDisplayScale(m_focusChannel, newVoltScale);
        m_model->setChannelDisplayOffset(m_focusChannel, -centerV);
    } else {
        const double newVoltScale = m_zoomStartVoltPerDiv * area.height() / pr.height();
        const double centerFromMidline = pr.center().y() - area.center().y();
        const double centerVoltage = m_zoomStartVerticalOffsetV +
            centerFromMidline * 8.0 * m_zoomStartVoltPerDiv / pr.height();
        setVerticalScale(newVoltScale);
        setVerticalOffsetV(centerVoltage);
    }
}

bool WaveformWidget::rollingView() const
{
    return !m_recordReplay && m_model && m_model->isRunning() &&
           !m_model->capturePreview().received && !m_model->completedCapture().received;
}

double WaveformWidget::boundedTimeOffset(double offsetMs) const
{
    const double span = 10.0 * m_timeScaleMs;
    const double duration = timelineDurationMs();
    if (rollingView()) {
        const double availableOffset = duration - span;
        return qBound(0.0, offsetMs, qMax(0.0, availableOffset));
    }
    if (duration <= 0.0) {
        const double limit = qMax(10.0, 5.0 * span);
        return qBound(-limit, offsetMs, limit);
    }
    // 双向平移下始终保留至少半屏（或短脉冲的一半）在屏内，防止拖出大片空白导致图像突跳到一角；
    // 同时在有 T0 触发基准时允许把 T0 完整拖到屏内 0%~100% 任意位置，避免跨屏拖拽被旧窗边界截断。
    const double keepInside = qMin(0.5 * duration, 0.5 * span);
    double minOffset = -(span - keepInside);
    double maxOffset = duration - keepInside;
    const bool hasTrigRef = m_recordReplay
        ? m_recordHasTrigger
        : (m_model && (m_model->capturePreview().received || m_model->completedCapture().received));
    if (hasTrigRef) {
        const double capEnd = dataRightEdgeMs();
        minOffset = qMin(minOffset, capEnd - span);
        maxOffset = qMax(maxOffset, capEnd);
    }
    return qBound(minOffset, offsetMs, maxOffset);
}

double WaveformWidget::timelineDurationMs() const
{
    if (m_recordReplay) return m_recordDurationMs;
    if (!m_model) return 0.0;
    const auto &preview = m_model->capturePreview();
    if (preview.received)
        return preview.points * 1000.0 / preview.sampleRate;
    const auto &completed = m_model->completedCapture();
    if (completed.received)
        return completed.points * 1000.0 / completed.sampleRate;
    double oldestMs = std::numeric_limits<double>::max();
    bool foundData = false;
    const quint32 mask = m_channelMask;
    const int nch = qMin(m_model->numChannels(), 32);
    for (int ch = 0; ch < nch; ++ch) {
        if (!(mask & (1u << ch))) continue;
        const ChannelData &channel = m_model->channelInfo(ch);
        if (channel.sampleRate <= 0.0) continue;
        quint64 count = 0;
        if (channel.offlineData) count = static_cast<quint64>(channel.samples.size());
        else if (channel.ring && channel.ring->indexed())
            count = qMax(m_model->totalPushed(), channel.ring->endPoint()) - channel.ring->firstPoint();
        else if (channel.ring) count = channel.ring->available();
        else count = static_cast<quint64>(channel.samples.size());
        if (count == 0) continue;
        oldestMs = qMin(oldestMs, count * 1000.0 / channel.sampleRate);
        foundData = true;
    }
    if (!foundData) return 0.0;
    return oldestMs;
}

double WaveformWidget::pixelToTimeFactor() const
{
    const QRect pr = mainPlotRect();
    if (pr.width() <= 1) return 0.0;
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    return winSpanMs * 1000.0 / double(pr.width() - 1);
}

double WaveformWidget::timeMsToX(double tMs, const QRect &r) const
{
    if (r.width() <= 1) return double(r.left());
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    if (winSpanMs <= 0.0) return double(r.left());
    const double winStartMs = winEndMs - winSpanMs;
    return r.left() + ((tMs - winStartMs) / winSpanMs) * double(r.width() - 1);
}

double WaveformWidget::xToTimeMs(double xPixel, const QRect &r) const
{
    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    if (r.width() <= 1 || winSpanMs <= 0.0) return winStartMs;
    return winStartMs + ((xPixel - r.left()) / double(r.width() - 1)) * winSpanMs;
}

double WaveformWidget::pixelToVoltageForChannelF(int ch, double yPixel, const QRect &r) const
{
    if (r.height() <= 0) return 0.0;
    const double vdiv = effectiveVerticalScale(ch);
    const double voff = effectiveVerticalOffset(ch);
    const double voltPerPix = (vdiv * 8.0) / double(r.height());
    return -voff + (double(r.center().y()) - yPixel) * voltPerPix;
}

double WaveformWidget::pixelToVoltageForChannel(int ch, int yPixel, const QRect &r) const
{
    return pixelToVoltageForChannelF(ch, double(yPixel), r);
}

double WaveformWidget::voltageToYForChannel(int ch, double v, const QRect &r) const
{
    if (r.height() <= 0) return double(r.center().y());
    if (!std::isfinite(v)) return double(r.center().y());
    const double vdiv = effectiveVerticalScale(ch);
    const double voff = effectiveVerticalOffset(ch);
    const double voltToPix = double(r.height()) / (8.0 * vdiv);
    return double(r.center().y()) - (v + voff) * voltToPix;
}

double WaveformWidget::xyValueToX(int ch, double v, const QRect &sq) const
{
    const double sX = effectiveVerticalScale(ch);
    const double oX = effectiveVerticalOffset(ch);
    return double(sq.center().x()) + ((v + oX) / sX) * (double(sq.width()) / 8.0);
}

double WaveformWidget::xToXyValue(int ch, double xPixel, const QRect &sq) const
{
    if (sq.width() <= 0) return 0.0;
    const double sX = effectiveVerticalScale(ch);
    const double oX = effectiveVerticalOffset(ch);
    return -oX + (xPixel - double(sq.center().x())) * (8.0 * sX / double(sq.width()));
}

double WaveformWidget::xyValueToY(int ch, double v, const QRect &sq) const
{
    const double sY = effectiveVerticalScale(ch);
    const double oY = effectiveVerticalOffset(ch);
    return double(sq.center().y()) - ((v + oY) / sY) * (double(sq.height()) / 8.0);
}

double WaveformWidget::yToXyValue(int ch, double yPixel, const QRect &sq) const
{
    if (sq.height() <= 0) return 0.0;
    const double sY = effectiveVerticalScale(ch);
    const double oY = effectiveVerticalOffset(ch);
    return -oY + (double(sq.center().y()) - yPixel) * (8.0 * sY / double(sq.height()));
}

double WaveformWidget::pixelToVoltage(int yPixel) const
{
    const int src = m_xyEnabled ? m_xyChY : activeCursorGroup().sourceA;
    return pixelToVoltageForChannel(src, yPixel, mainPlotRect());
}

double WaveformWidget::trigLevelToY(double volt) const
{
    const int trigCh = (m_model && m_model->trigSource() >= 0) ? m_model->trigSource() : m_focusChannel;
    return voltageToYForChannel(trigCh, volt, mainPlotRect());
}

void WaveformWidget::setSerialDecodeOverlay(const SerialDecoderConfig &cfg, const SerialDecodeResult &result)
{
    const bool wasDiff = serialDiffVisible();
    const bool diffAppearanceChanged =
        (m_serialCfg.enabled != cfg.enabled) ||
        (m_serialCfg.differential != cfg.differential) ||
        (m_serialCfg.showDiffTrace != cfg.showDiffTrace) ||
        (m_serialCfg.chA != cfg.chA) ||
        (m_serialCfg.chB != cfg.chB);
    m_serialCfg = cfg;
    m_serialResult = result;
    if (cfg.enabled || m_activeDecodeBus == ProtocolBusKind::Serial) {
        m_activeDecodeBus = ProtocolBusKind::Serial;
        m_spiHits.clear();
    }
    if (m_selectedSerialFrame >= 0 && quint64(m_selectedSerialFrame) >= m_serialResult.frameCount())
        m_selectedSerialFrame = -1;
    if (wasDiff != serialDiffVisible() || (serialDiffVisible() && diffAppearanceChanged))
        invalidateTraceCache();
    update();
}

void WaveformWidget::setSelectedSerialFrame(int frameIndex)
{
    if (m_selectedSerialFrame == frameIndex) return;
    m_selectedSerialFrame = frameIndex;
    update();
}

void WaveformWidget::setSpiDecodeOverlay(const SpiDecoderConfig &cfg, const SpiDecodeResult &result)
{
    const bool wasDiff = serialDiffVisible();
    m_spiCfg = cfg;
    m_spiResult = result;
    if (cfg.enabled || m_activeDecodeBus == ProtocolBusKind::Spi) {
        m_activeDecodeBus = ProtocolBusKind::Spi;
        m_serialHits.clear();
    }
    if (m_selectedSpiWord >= 0 && quint64(m_selectedSpiWord) >= m_spiResult.wordCount())
        m_selectedSpiWord = -1;
    if (wasDiff != serialDiffVisible())
        invalidateTraceCache();
    update();
}

void WaveformWidget::setSelectedSpiWord(int wordIndex)
{
    if (m_selectedSpiWord == wordIndex) return;
    m_selectedSpiWord = wordIndex;
    update();
}

void WaveformWidget::setBusDecodeOverlay(ProtocolBusKind bus, bool enabled, bool showBusOverlay,
                                         bool showThresholdLine, int chA, int chB,
                                         double threshHiV, double threshLoV,
                                         const BusDecodeResult &result)
{
    const bool wasDiff = serialDiffVisible();
    m_busOverlayEnabled = enabled;
    m_busShowRibbon = showBusOverlay;
    m_busShowThresh = showThresholdLine;
    m_busChA = chA;
    m_busChB = chB;
    m_busThreshHiV = threshHiV;
    m_busThreshLoV = threshLoV;
    m_busResult = result;
    if (enabled || m_activeDecodeBus == bus) {
        m_activeDecodeBus = bus;
        m_serialHits.clear();
        m_spiHits.clear();
    }
    if (m_selectedBusFrame >= int(qMin<quint64>(m_busResult.frameCount(), 0x7FFFFFFFULL)))
        m_selectedBusFrame = -1;
    if (wasDiff != serialDiffVisible())
        invalidateTraceCache();
    update();
}

void WaveformWidget::setSelectedBusFrame(int frameIndex)
{
    if (m_selectedBusFrame == frameIndex) return;
    m_selectedBusFrame = frameIndex;
    update();
}

QString WaveformWidget::busTooltipText(int frameIndex) const
{
    if (frameIndex < 0 || quint64(frameIndex) >= m_busResult.frameCount())
        return {};
    const BusDecodedFrame f = m_busResult.frameAt(quint64(frameIndex));
    return QStringLiteral("[%1] %2  |  %3\n%4\n%5 ~ %6 ms (%7)")
        .arg(f.typeTag, f.idText, f.dataText, f.detailText)
        .arg(f.startTimeMs, 0, 'f', 4)
        .arg(f.endTimeMs, 0, 'f', 4)
        .arg(f.statusText);
}

void WaveformWidget::drawBusDecodeOverlay(QPainter &p, const QRect &r)
{
    if (!m_busOverlayEnabled || m_xyEnabled || r.width() < 60 || r.height() < 40)
        return;

    p.save();
    p.setClipRect(r);

    if (m_busShowThresh && m_model) {
        const int nch = m_model->numChannels();
        auto drawThreshLine = [&](int ch, double v, const QString &lbl) {
            if (ch < 0 || ch >= nch) return;
            const double y = voltageToYForChannel(ch, v, r);
            if (y < r.top() || y > r.bottom()) return;
            const QColor col = m_model->channelInfo(ch).color;
            p.setPen(QPen(col.lighter(120), 1, Qt::DashLine));
            p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
            p.setPen(col.lighter(135));
            p.drawText(r.left() + 6, int(y) - 3, lbl);
        };
        drawThreshLine(m_busChA, m_busThreshHiV,
                       QStringLiteral("%1 Thr %2V").arg(BusProtocolDecoders::busDisplayName(m_activeDecodeBus)).arg(m_busThreshHiV, 0, 'f', 2));
        if (m_busChB >= 0 && m_busChB != m_busChA && !qFuzzyCompare(m_busThreshLoV + 100.0, m_busThreshHiV + 100.0)) {
            drawThreshLine(m_busChB, m_busThreshLoV,
                           QStringLiteral("Low Thr %1V").arg(m_busThreshLoV, 0, 'f', 2));
        }
    }

    if (!m_busShowRibbon) {
        p.restore();
        return;
    }

    if (m_busResult.overviewTooCoarse) {
        const QRect warnRect(r.left() + 8, r.bottom() - 24, qMin(460, r.width() - 16), 20);
        p.setPen(QColor(0x6B, 0x51, 0x20));
        p.setBrush(QColor(0x16, 0x18, 0x1F, 225));
        p.drawRoundedRect(warnRect, 2, 2);
        QFont f = p.font();
        f.setPointSize(8);
        p.setFont(f);
        p.setPen(QColor(0xF0, 0xAD, 0x4E));
        p.drawText(warnRect.adjusted(8, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft,
                   m_busResult.summaryNote.isEmpty()
                       ? QStringLiteral("概览降采样区间不解码，请放大至 1:1 采样窗口")
                       : m_busResult.summaryNote);
        p.restore();
        return;
    }

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    if (winSpanMs <= 0.0) {
        p.restore();
        return;
    }
    const double winStartMs = winEndMs - winSpanMs;
    auto timeToX = [&](double tMs) -> double {
        return double(r.left()) + (tMs - winStartMs) / winSpanMs * double(qMax(1, r.width() - 1));
    };

    const int trackH = 22;
    const int yTop = r.bottom() - 4 - trackH;
    if (yTop < r.top()) {
        p.restore();
        return;
    }

    p.fillRect(QRect(r.left(), yTop, r.width(), trackH), QColor(0x0B, 0x11, 0x1A, 210));
    p.setPen(QColor(0x22, 0x32, 0x46));
    p.drawLine(r.left(), yTop, r.right(), yTop);
    p.drawLine(r.left(), yTop + trackH, r.right(), yTop + trackH);

    QFont f = p.font();
    f.setPointSize(8);
    p.setFont(f);
    const QFontMetrics fm = p.fontMetrics();
    const QString tag = BusProtocolDecoders::busDisplayName(m_activeDecodeBus);
    const int tagW = fm.horizontalAdvance(tag) + 12;
    const QRect tagRect(r.left() + 2, yTop + 2, tagW, trackH - 4);
    p.setPen(QColor(0x39, 0xA5, 0xC8));
    p.setBrush(QColor(0x12, 0x26, 0x36));
    p.drawRoundedRect(tagRect, 2, 2);
    p.setPen(QColor(0xE0, 0xF4, 0xFF));
    p.drawText(tagRect, Qt::AlignCenter, tag);

    const int contentLeft = tagRect.right() + 4;

    auto roleColors = [](BusOverlayRole role, bool selected, bool frameErr,
                         QColor &border, QColor &fill, QColor &txt) {
        if (role == BusOverlayRole::Error || frameErr) {
            border = QColor(0xE0, 0x56, 0x66);
            fill   = QColor(0x47, 0x16, 0x1E, 235);
            txt    = QColor(0xFF, 0xB8, 0xBF);
        } else if (role == BusOverlayRole::Control) {
            border = QColor(0xC9, 0x9B, 0x3B);
            fill   = QColor(0x33, 0x28, 0x14, 235);
            txt    = QColor(0xFF, 0xE2, 0x99);
        } else if (role == BusOverlayRole::Address) {
            border = QColor(0x39, 0xA5, 0xC8);
            fill   = QColor(0x16, 0x35, 0x4A, 235);
            txt    = QColor(0xEA, 0xF6, 0xFC);
        } else if (role == BusOverlayRole::Meta) {
            border = QColor(0x7B, 0x68, 0xCC);
            fill   = QColor(0x26, 0x1E, 0x42, 235);
            txt    = QColor(0xDF, 0xD6, 0xFF);
        } else {
            border = QColor(0x2D, 0xA8, 0x76);
            fill   = QColor(0x14, 0x3A, 0x2E, 235);
            txt    = QColor(0xE2, 0xFA, 0xEF);
        }
        if (selected) {
            border = QColor(0x79, 0xDB, 0xFF);
            fill = fill.lighter(135);
        }
    };

    const quint64 totalFrames = m_busResult.frameCount();
    quint64 startIdx = m_busResult.lowerBoundFrameByTime(winStartMs);
    if (startIdx > 0) --startIdx;
    int drawnCount = 0;
    for (quint64 idx = startIdx; idx < totalFrames; ++idx) {
        const BusDecodedFrame fr = m_busResult.frameAt(idx);
        if (fr.endTimeMs < winStartMs) continue;
        if (fr.startTimeMs > winEndMs) break;
        if (++drawnCount > 2500) break;
        const int fIdx = int(qMin<quint64>(idx, 0x7FFFFFFFULL));
        const bool selected = (fIdx == m_selectedBusFrame);
        const double fx0 = qMax(double(contentLeft), timeToX(fr.startTimeMs));
        const double fx1 = qMin(double(r.right()), timeToX(fr.endTimeMs));
        const double fWidth = fx1 - fx0;
        if (fWidth < 1.0) continue;

        const QRect frameHit(int(std::floor(fx0)), yTop + 1, qMax(3, int(std::ceil(fWidth))), trackH - 2);
        m_busHits.append({fIdx, frameHit});

        if (!fr.spans.isEmpty() && fWidth >= double(fr.spans.size()) * 22.0) {
            for (const auto &sp : fr.spans) {
                const double sx0 = qMax(double(contentLeft), timeToX(sp.startTimeMs));
                const double sx1 = qMin(double(r.right()), timeToX(sp.endTimeMs));
                const int sw = qMax(2, int(std::ceil(sx1 - sx0)));
                const QRect box(int(std::floor(sx0)), yTop + 2, sw, trackH - 4);
                QColor border, fill, txt;
                roleColors(sp.role, selected, false, border, fill, txt);
                p.setPen(QPen(border, selected ? 1.5 : 1.0));
                p.setBrush(fill);
                p.drawRoundedRect(box, 2, 2);
                if (sw >= 14) {
                    p.setPen(txt);
                    const QString elided = fm.elidedText(sp.text, Qt::ElideRight, sw - 4);
                    p.drawText(box.adjusted(2, 0, -2, 0), Qt::AlignCenter, elided);
                }
            }
        } else {
            QColor border, fill, txt;
            roleColors(fr.hasError ? BusOverlayRole::Error : BusOverlayRole::Address,
                       selected, fr.hasError, border, fill, txt);
            p.setPen(QPen(border, selected ? 1.5 : 1.0));
            p.setBrush(fill);
            p.drawRoundedRect(frameHit.adjusted(0, 1, 0, -1), 2, 2);
            if (frameHit.width() >= 18) {
                p.setPen(txt);
                const QString elided = fm.elidedText(fr.overlayShortText, Qt::ElideRight, frameHit.width() - 6);
                p.drawText(frameHit.adjusted(3, 0, -3, 0), Qt::AlignCenter, elided);
            }
        }
    }

    p.restore();
}

QString WaveformWidget::serialTooltipText(int frameIndex) const
{
    if (frameIndex < 0 || quint64(frameIndex) >= m_serialResult.frameCount())
        return {};
    const SerialDecodedFrame fr = m_serialResult.frameAt(quint64(frameIndex));
    return QStringLiteral("[%1] %2  |  ASCII: %3  |  %4  |  %5 ~ %6 ms")
        .arg(fr.busLabel(m_serialCfg.protocol),
             fr.formatValue(m_serialCfg.radix, m_serialCfg.dataBits),
             fr.asciiChar(),
             fr.statusText())
        .arg(fr.startTimeMs, 0, 'f', 4)
        .arg(fr.endTimeMs, 0, 'f', 4);
}

QString WaveformWidget::spiTooltipText(int wordIndex) const
{
    if (wordIndex < 0 || quint64(wordIndex) >= m_spiResult.wordCount())
        return {};
    const SpiDecodedWord w = m_spiResult.wordAt(quint64(wordIndex));
    QStringList parts;
    parts << QStringLiteral("事务 #%1").arg(w.transactionId);
    parts << QStringLiteral("字 #%1").arg(wordIndex);
    if (w.hasMosi)
        parts << QStringLiteral("MOSI: %1").arg(w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits));
    if (w.hasMiso)
        parts << QStringLiteral("MISO: %1").arg(w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits));
    parts << w.statusText();
    parts << QStringLiteral("%1 ~ %2").arg(
        ScopeDsp::formatSiValue(w.startTimeMs / 1000.0, QStringLiteral("s"), 4),
        ScopeDsp::formatSiValue(w.endTimeMs / 1000.0, QStringLiteral("s"), 4));
    return parts.join(QStringLiteral("  |  "));
}

void WaveformWidget::focusTimeRangeMs(double startMs, double endMs)
{
    const double a = qMin(startMs, endMs);
    const double b = qMax(startMs, endMs);
    const double spanMs = qMax(0.00002, b - a);
    const double maxFullSpanMs = 10.0 * boundedTimeScale(100000.0);
    const double desiredWindowMs = qBound(0.0001, spanMs * 2.2, maxFullSpanMs);
    const double centerMs = 0.5 * (a + b);
    const double fullSpanMs = 10.0 * m_timeScaleMs;
    const double dataEnd = dataRightEdgeMs();
    const double dur = timelineDurationMs();
    const double capStart = dataEnd - dur;

    auto panOverviewForRange = [&]() {
        const double fullEndMs = visibleEndMs();
        const double fullStartMs = fullEndMs - fullSpanMs;
        if (a < fullStartMs + 0.02 * fullSpanMs || b > fullEndMs - 0.02 * fullSpanMs) {
            double wantEnd = centerMs + 0.5 * fullSpanMs;
            if (dur > 0.0 && dur >= fullSpanMs)
                wantEnd = qBound(capStart + fullSpanMs, wantEnd, dataEnd);
            setTimeOffsetMs(dataEnd - wantEnd);
        }
    };

    // 存储回放模式下没有“跟随时基缩窄硬件采长”的约束：
    //   1) 若当前主视窗比目标区间宽超过 500x（超出 M Zoom 500x 上限），直接缩放主时基居中定位，避免看不清目标字；
    //   2) 若目标区间反而宽于当前主视窗（例如从单字切回长报文），同步放宽主时基使整包完整入镜；
    //   3) 其余 1.15x..500x 区间可开启双视窗 M Zoom（下窗由独立高清 m_recordZoomWindow 满采样率渲染）。
    if (m_recordReplay && (fullSpanMs > desiredWindowMs * 500.0 || desiredWindowMs > fullSpanMs * 1.05)) {
        const double targetScale = boundedTimeScale(qMax(0.00001, desiredWindowMs / 10.0));
        const double targetSpan = targetScale * 10.0;
        double wantEnd = centerMs + 0.5 * targetSpan;
        if (dur > 0.0 && dur >= targetSpan)
            wantEnd = qBound(capStart + targetSpan, wantEnd, dataEnd);
        const bool wasZoomed = m_zoomEnabled;
        if (wasZoomed) {
            m_zoomEnabled = false;
            m_zoomCenterRatio = 0.5;
            m_recordZoomWindow = {};
            m_recordZoomFirst = 0;
            m_recordZoomEnd = 0;
        }
        setView(targetScale, m_voltPerDiv, dataEnd - wantEnd, m_verticalOffsetV);
        if (wasZoomed) {
            clearPersistence();
            refreshCursorReadouts();
            emit zoomStateChanged(false, m_zoomFactor);
        }
        return;
    }

    // 保留主时基不变（避免“跟随时基”缩窄硬件采样长度），宽于目标区间约 1.15 倍即改用双视窗 Zoom 精确定位
    if (fullSpanMs > desiredWindowMs * 1.15) {
        panOverviewForRange();
        const double fullEndMs = visibleEndMs();
        const double fullStartMs = fullEndMs - fullSpanMs;
        const double factor = qBound(1.5, fullSpanMs / desiredWindowMs, 500.0);
        const double halfRatio = 0.5 / factor;
        const double ratio = qBound(halfRatio, (centerMs - fullStartMs) / qMax(1e-9, fullSpanMs), 1.0 - halfRatio);
        m_zoomEnabled = true;
        m_zoomFactor = factor;
        m_zoomCenterRatio = ratio;
        invalidateTraceCache();
        clearPersistence();
        refreshCursorReadouts();
        emit zoomStateChanged(m_zoomEnabled, m_zoomFactor);
        emitViewChanged();
        update();
        return;
    }

    const bool wasZoomed = m_zoomEnabled;
    if (wasZoomed) {
        m_zoomEnabled = false;
        m_zoomCenterRatio = 0.5;
        invalidateTraceCache();
    }
    double wantEnd = centerMs + 0.5 * fullSpanMs;
    if (dur > 0.0 && dur >= fullSpanMs)
        wantEnd = qBound(capStart + fullSpanMs, wantEnd, dataEnd);
    setTimeOffsetMs(dataEnd - wantEnd);
    if (wasZoomed) {
        clearPersistence();
        refreshCursorReadouts();
        emit zoomStateChanged(false, m_zoomFactor);
        emitViewChanged();
        update();
    }
}

void WaveformWidget::drawSerialDiffTrace(QPainter &p, const QRect &pr)
{
    if (!m_model || !serialDiffVisible()) return;
    const int chA = m_serialCfg.chA;
    const int chB = m_serialCfg.chB;

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    if (winSpanMs <= 0.0) return;

    const double vdiv = effectiveVerticalScale(chA);
    const double voff = effectiveVerticalOffset(chA);
    const QColor diffColor(0x4C, 0xE0, 0x9B);

    const QVector<WaveDataView::DiffTraceSlice> slices =
        WaveDataView::extractVisibleDiff(m_model, this, chA, chB, winEndMs, winSpanMs);
    for (const auto &sl : slices) {
        if (sl.values.size() < 2 || sl.spanPts <= 0.0) continue;
        drawSeriesTrace(p, pr, sl.values, 0, sl.values.size(),
                        sl.firstIdxExact, sl.spanPts, vdiv, voff, diffColor, false);
    }
}

void WaveformWidget::drawSerialDecodeOverlay(QPainter &p, const QRect &r)
{
    if (!m_model || !m_serialCfg.enabled || !r.isValid())
        return;

    p.save();
    p.setClipRect(r);

    if (m_serialCfg.showThresholdLine) {
        const int thrCh = qBound(0, m_serialCfg.chA, m_model->numChannels() - 1);
        const double yThr = voltageToYForChannel(thrCh, m_serialCfg.thresholdV, r);
        const double yHi = voltageToYForChannel(thrCh, m_serialCfg.thresholdV + m_serialCfg.hysteresisV, r);
        const double yLo = voltageToYForChannel(thrCh, m_serialCfg.thresholdV - m_serialCfg.hysteresisV, r);
        if (m_serialCfg.hysteresisV > 0.0) {
            const int bandTop = qMax(r.top(), int(std::floor(qMin(yHi, yLo))));
            const int bandBot = qMin(r.bottom(), int(std::ceil(qMax(yHi, yLo))));
            if (bandBot > bandTop)
                p.fillRect(QRect(r.left(), bandTop, r.width(), bandBot - bandTop), QColor(0xF0, 0xAD, 0x4E, 22));
        }
        if (yThr >= r.top() && yThr <= r.bottom()) {
            p.setPen(QPen(QColor(0xF0, 0xAD, 0x4E, 220), 1.0, Qt::DashLine));
            p.drawLine(QPointF(r.left(), yThr), QPointF(r.right(), yThr));
            QFont f = p.font();
            f.setPointSize(8);
            p.setFont(f);
            const QString tag = m_serialCfg.differential
                ? QStringLiteral("差分阈值 %1 V").arg(m_serialCfg.thresholdV, 0, 'f', 2)
                : QStringLiteral("阈值 %1 V").arg(m_serialCfg.thresholdV, 0, 'f', 2);
            const int tw = p.fontMetrics().horizontalAdvance(tag) + 10;
            const int ty = qBound(r.top() + 2, int(std::round(yThr)) - 17, r.bottom() - 18);
            const bool collideTrigger = m_showTriggerLevel &&
                                        std::fabs(yThr - trigLevelToY(m_trigLevelV)) < 22.0;
            const int tx = collideTrigger ? (r.left() + 8) : (r.right() - tw - 6);
            const QRect tagRect(tx, ty, tw, 15);
            p.fillRect(tagRect, QColor(0x0D, 0x13, 0x1D, 210));
            p.setPen(QColor(0xF0, 0xAD, 0x4E));
            p.drawText(tagRect, Qt::AlignCenter, tag);
        }
    }

    if (!m_serialCfg.showBusOverlay) {
        p.restore();
        return;
    }

    if (m_serialResult.overviewTooCoarse) {
        const QRect warnRect(r.left() + 8, r.bottom() - 24, qMin(460, r.width() - 16), 20);
        p.setPen(QColor(0x6B, 0x51, 0x20));
        p.setBrush(QColor(0x16, 0x18, 0x1F, 225));
        p.drawRoundedRect(warnRect, 2, 2);
        QFont f = p.font();
        f.setPointSize(8);
        p.setFont(f);
        p.setPen(QColor(0xF0, 0xAD, 0x4E));
        p.drawText(warnRect.adjusted(8, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft,
                   QStringLiteral("概览降采样区间不解码，请放大至 1:1 采样窗口或点击「全记录后台解码」"));
        p.restore();
        return;
    }

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    if (winSpanMs <= 0.0) {
        p.restore();
        return;
    }
    const double winStartMs = winEndMs - winSpanMs;
    auto timeToX = [&](double tMs) -> double {
        return double(r.left()) + (tMs - winStartMs) / winSpanMs * double(r.width());
    };

    const bool dualBus = m_serialCfg.hasRxBus();
    const int trackH = 20;
    const int gap = 2;
    const int busCount = dualBus ? 2 : 1;

    QFont f = p.font();
    f.setPointSize(8);
    p.setFont(f);
    const QFontMetrics fm = p.fontMetrics();

    const quint64 nFrames = m_serialResult.frameCount();
    const quint64 nPkts = m_serialResult.packetCount();
    const double maxFrameMs = 20.0 * 1000.0 / qMax(50, m_serialCfg.baudRate);
    auto lowerBoundFrame = [&](double targetMs) -> quint64 {
        if (m_serialResult.store)
            return m_serialResult.store->lowerBoundFrameByTime(targetMs);
        auto it = std::lower_bound(
            m_serialResult.frames.cbegin(), m_serialResult.frames.cend(), targetMs,
            [](const SerialDecodedFrame &fr, double target) { return fr.startTimeMs < target; });
        return quint64(it - m_serialResult.frames.cbegin());
    };
    auto lowerBoundPktByEnd = [&](double targetMs) -> quint64 {
        if (m_serialResult.store)
            return m_serialResult.store->lowerBoundPacketByEndTime(targetMs);
        auto it = std::lower_bound(
            m_serialResult.packets.cbegin(), m_serialResult.packets.cend(), targetMs,
            [](const SerialDecodedPacket &pkt, double target) { return pkt.endTimeMs < target; });
        return quint64(it - m_serialResult.packets.cbegin());
    };
    auto anyPktErrorInRange = [&](quint64 lo, quint64 hi, int busId) -> bool {
        if (lo >= hi || lo >= nPkts) return false;
        const quint64 end = qMin(hi, nPkts);
        if (m_serialResult.store) {
            if (!dualBus)
                return m_serialResult.store->anyPacketErrorInRange(lo, end);
            if (end - lo <= 32ULL) {
                for (quint64 k = lo; k < end; ++k) {
                    const SerialDecodedPacket p = m_serialResult.packetHeaderAt(k);
                    if (p.busId == busId && p.errorCount > 0) return true;
                }
                return false;
            }
            return m_serialResult.store->anyPacketErrorInRange(lo, end);
        }
        for (quint64 k = lo; k < end; ++k) {
            const auto &p = m_serialResult.packets.at(int(k));
            if ((!dualBus || p.busId == busId) && p.errorCount > 0) return true;
        }
        return false;
    };

    const quint64 startIdx = lowerBoundFrame(winStartMs - maxFrameMs);
    const quint64 startPktIdx = lowerBoundPktByEnd(winStartMs);

    for (int busId = 0; busId < busCount; ++busId) {
        const int yTop = r.bottom() - 4 - (busCount - busId) * trackH - (busCount - 1 - busId) * gap;
        if (yTop < r.top()) continue;

        p.fillRect(QRect(r.left(), yTop, r.width(), trackH), QColor(0x0B, 0x11, 0x1A, 205));
        p.setPen(QColor(0x22, 0x32, 0x46));
        p.drawLine(r.left(), yTop, r.right(), yTop);
        p.drawLine(r.left(), yTop + trackH, r.right(), yTop + trackH);

        const QString busTag = (busCount > 1)
            ? (busId == 0 ? QStringLiteral("TX") : QStringLiteral("RX"))
            : (m_serialCfg.protocol == SerialProtocol::Rs485 ? QStringLiteral("485") : QStringLiteral("BUS"));
        const int tagW = fm.horizontalAdvance(busTag) + 10;
        const int contentLeft = r.left() + tagW + 4;

        QVector<quint64> visFrames;
        visFrames.reserve(142);
        for (quint64 i = startIdx; i < nFrames; ++i) {
            const SerialDecodedFrame fr = m_serialResult.frameAt(i);
            if (fr.startTimeMs > winEndMs) break;
            if (fr.busId != busId || fr.endTimeMs < winStartMs) continue;
            visFrames.append(i);
            if (visFrames.size() > 140) break;
        }

        bool packetMode = (visFrames.size() > 140);
        if (!packetMode && !visFrames.isEmpty()) {
            double totalPx = 0.0;
            for (quint64 idx : visFrames) {
                const SerialDecodedFrame fr = m_serialResult.frameAt(idx);
                const double x0 = qMax(double(contentLeft), timeToX(fr.startTimeMs));
                const double x1 = qMin(double(r.right()), timeToX(fr.endTimeMs));
                totalPx += qMax(0.0, x1 - x0);
            }
            packetMode = (totalPx / visFrames.size() < 22.0);
        }

        const QColor normBorder = (busId == 1) ? QColor(0x2D, 0xA8, 0x76) : QColor(0x39, 0xA5, 0xC8);
        const QColor normFill   = (busId == 1) ? QColor(0x14, 0x3A, 0x2E, 230) : QColor(0x16, 0x35, 0x4A, 230);
        const QColor normText   = (busId == 1) ? QColor(0xE2, 0xFA, 0xEF) : QColor(0xEA, 0xF6, 0xFC);

        if (packetMode) {
            p.setRenderHint(QPainter::Antialiasing, false);
            int lastDrawnX = -1000000;
            bool lastDrawnErr = false;
            const double invWidth = (r.width() > 0) ? (winSpanMs / double(r.width())) : 0.0;

            for (quint64 i = startPktIdx; i < nPkts; ) {
                const SerialDecodedPacket pkt = m_serialResult.packetHeaderAt(i);
                if (pkt.startTimeMs > winEndMs) break;
                if (pkt.busId != busId || pkt.endTimeMs < winStartMs) {
                    ++i;
                    continue;
                }
                const double rawX1 = timeToX(pkt.endTimeMs);
                if (rawX1 <= contentLeft) { ++i; continue; }
                const double x0 = qMax(double(contentLeft), timeToX(pkt.startTimeMs));
                const double x1 = qMin(double(r.right()), rawX1);
                if (x1 <= x0) { ++i; continue; }
                const int ix0 = qRound(x0);
                const int w = qMax(4, qRound(x1 - x0));
                bool err = (pkt.errorCount > 0);
                bool sel = (m_selectedSerialFrame >= 0 &&
                            m_selectedSerialFrame >= pkt.firstFrameIdx &&
                            m_selectedSerialFrame < pkt.firstFrameIdx + pkt.frameCount);

                // O(W_px * log N) 像素桶二分跳跃：同一 2px 密集簇直接跳转，同时用错误位图保真标红！
                quint64 nextI = i + 1ULL;
                if (nextI < nPkts && invWidth > 0.0) {
                    const SerialDecodedPacket nxtPkt = m_serialResult.packetHeaderAt(nextI);
                    if (timeToX(nxtPkt.startTimeMs) < double(ix0 + 2)) {
                        const double jumpMs = winStartMs + double(ix0 + 2 - r.left()) * invWidth;
                        const quint64 jumped = lowerBoundPktByEnd(jumpMs);
                        if (jumped > nextI) {
                            if (!err && anyPktErrorInRange(nextI, jumped, busId))
                                err = true;
                            if (!sel && m_selectedSerialFrame >= 0 &&
                                m_selectedSerialFrame >= pkt.firstFrameIdx) {
                                if (jumped >= nPkts) {
                                    sel = true;
                                } else {
                                    const SerialDecodedPacket endPkt = m_serialResult.packetHeaderAt(jumped);
                                    if (m_selectedSerialFrame < endPkt.firstFrameIdx)
                                        sel = true;
                                }
                            }
                            nextI = jumped;
                        }
                    }
                }

                if (!sel && ix0 < lastDrawnX + 2 && (!err || lastDrawnErr)) {
                    i = nextI;
                    continue;
                }
                lastDrawnX = ix0;
                lastDrawnErr = err;

                const QRect box(ix0, yTop + 1, w, trackH - 2);
                m_serialHits.append({pkt.firstFrameIdx, box});

                p.setPen(QPen(sel ? QColor(0xFF, 0xD1, 0x66) : (err ? QColor(0xF0, 0x54, 0x54) : normBorder),
                              sel ? 2.0 : 1.0));
                p.setBrush(err ? QColor(0x52, 0x1A, 0x20, 235) : normFill);
                if (w >= 8)
                    p.drawRoundedRect(box, 2, 2);
                else
                    p.drawRect(box);

                if (w >= 26) {
                    const QString hexText = m_serialResult.formatPacketHex(i, m_serialCfg.dataBits, 32);
                    const QString txt = fm.elidedText(hexText, Qt::ElideRight, w - 8);
                    p.setPen(err ? QColor(0xFF, 0xD6, 0xD6) : normText);
                    p.drawText(box.adjusted(4, 0, -4, 0), Qt::AlignCenter, txt);
                }
                i = nextI;
            }
        } else {
            for (quint64 idx : visFrames) {
                const SerialDecodedFrame fr = m_serialResult.frameAt(idx);
                const double rawX0 = timeToX(fr.startTimeMs);
                const double rawX1 = timeToX(fr.endTimeMs);
                if (rawX1 <= contentLeft) continue;
                const double x0 = qMax(double(contentLeft), rawX0);
                const double x1 = qMin(double(r.right()), rawX1);
                if (x1 <= x0) continue;
                const double w = qMax(5.0, x1 - x0);
                const QRect hitBox(qRound(x0), yTop, qMax(5, qRound(w)), trackH);
                if (idx < quint64(std::numeric_limits<int>::max()))
                    m_serialHits.append({int(idx), hitBox});

                const bool err = fr.hasError();
                const bool sel = (m_selectedSerialFrame >= 0 && idx == quint64(m_selectedSerialFrame));
                p.setPen(QPen(sel ? QColor(0xFF, 0xD1, 0x66) : (err ? QColor(0xF0, 0x54, 0x54) : normBorder),
                              sel ? 2.0 : 1.0));
                p.setBrush(err ? QColor(0x52, 0x1A, 0x20, 235) : normFill);

                const double yt = yTop + 1.5;
                const double yb = yTop + trackH - 1.5;
                const double ym = 0.5 * (yt + yb);
                if (w >= 11.0) {
                    const double c = qMin(5.0, w * 0.22);
                    QPolygonF hex;
                    hex << QPointF(x0, ym) << QPointF(x0 + c, yt)
                        << QPointF(x0 + w - c, yt) << QPointF(x0 + w, ym)
                        << QPointF(x0 + w - c, yb) << QPointF(x0 + c, yb);
                    p.setRenderHint(QPainter::Antialiasing, true);
                    p.drawPolygon(hex);
                    p.setRenderHint(QPainter::Antialiasing, false);
                } else {
                    p.drawRect(QRectF(x0, yt, w, yb - yt));
                }

                if (w >= 20.0) {
                    QString label = fr.formatValue(m_serialCfg.radix, m_serialCfg.dataBits);
                    if (fr.isBreak) label = QStringLiteral("BRK");
                    else if (fr.framingError) label = label + QStringLiteral("!");
                    else if (fr.parityError) label = label + QStringLiteral("*");
                    const QString txt = fm.elidedText(label, Qt::ElideRight, int(w) - 8);
                    p.setPen(err ? QColor(0xFF, 0xD6, 0xD6) : normText);
                    p.drawText(QRectF(x0 + 4, yt, w - 8, yb - yt), Qt::AlignCenter, txt);
                }
            }
        }

        const QRect tagBox(r.left() + 2, yTop + 2, tagW, trackH - 4);
        p.setPen(normBorder);
        p.setBrush(QColor(0x0D, 0x13, 0x1D, 235));
        p.drawRoundedRect(tagBox, 2, 2);
        p.setPen(normText);
        p.drawText(tagBox, Qt::AlignCenter, busTag);
    }

    p.restore();
}

void WaveformWidget::drawSpiDecodeOverlay(QPainter &p, const QRect &r)
{
    if (!m_model || !m_spiCfg.enabled || !r.isValid())
        return;

    p.save();
    p.setClipRect(r);

    if (m_spiCfg.showThresholdLine) {
        const int nch = m_model->numChannels();
        const bool hasTrigBadge = m_recordReplay ? m_recordHasTriggerLevel
                                                 : (m_showTriggerMarkers && m_showTriggerLevel);
        const double trigY = trigLevelToY(m_trigLevelV);
        QVector<QRect> placedTagRects;

        auto drawChannelThreshold = [&](int ch, double thrV, double halfHystV,
                                        const QString &prefix, const QColor &lineColor, bool drawBand) {
            if (ch < 0 || ch >= nch || !analogTraceVisible(ch))
                return;
            const double yThr = voltageToYForChannel(ch, thrV, r);
            if (drawBand && halfHystV > 0.0) {
                const double yHi = voltageToYForChannel(ch, thrV + halfHystV, r);
                const double yLo = voltageToYForChannel(ch, thrV - halfHystV, r);
                const int bandTop = qMax(r.top(), int(std::floor(qMin(yHi, yLo))));
                const int bandBot = qMin(r.bottom(), int(std::ceil(qMax(yHi, yLo))));
                if (bandBot > bandTop) {
                    QColor bandCol = lineColor;
                    bandCol.setAlpha(24);
                    p.fillRect(QRect(r.left(), bandTop, r.width(), bandBot - bandTop), bandCol);
                }
            }
            if (yThr >= r.top() && yThr <= r.bottom()) {
                QColor penCol = lineColor;
                penCol.setAlpha(220);
                p.setPen(QPen(penCol, 1.0, Qt::DashLine));
                p.drawLine(QPointF(r.left(), yThr), QPointF(r.right(), yThr));

                QFont f = p.font();
                f.setPointSize(8);
                p.setFont(f);
                const QString tag = QStringLiteral("%1 %2 V").arg(prefix).arg(thrV, 0, 'f', 2);
                const int tw = p.fontMetrics().horizontalAdvance(tag) + 10;
                int ty = qBound(r.top() + 2, int(std::round(yThr)) - 17, r.bottom() - 18);
                const bool collideTrigger = hasTrigBadge && std::fabs(yThr - trigY) < 22.0;
                int tx = collideTrigger ? (r.left() + 8) : (r.right() - tw - 6);
                QRect tagRect(tx, ty, tw, 15);
                for (const QRect &prevRect : placedTagRects) {
                    if (tagRect.intersects(prevRect)) {
                        if (tx > r.center().x()) {
                            tx = r.left() + 8;
                            tagRect.moveLeft(tx);
                        }
                        if (tagRect.intersects(prevRect)) {
                            ty = qBound(r.top() + 2, prevRect.bottom() + 2, r.bottom() - 18);
                            tagRect.moveTop(ty);
                        }
                    }
                }
                placedTagRects.append(tagRect);
                p.fillRect(tagRect, QColor(0x0D, 0x13, 0x1D, 215));
                p.setPen(lineColor);
                p.drawText(tagRect, Qt::AlignCenter, tag);
            }
        };

        const QColor sclkCol = (m_spiCfg.perChannelThreshold && m_spiCfg.sclkCh >= 0 && m_spiCfg.sclkCh < nch)
            ? m_model->channelInfo(m_spiCfg.sclkCh).color
            : QColor(0xF0, 0xAD, 0x4E);
        const QString sclkPrefix = m_spiCfg.perChannelThreshold
            ? QStringLiteral("SCLK Thr")
            : QStringLiteral("SPI Thr");
        drawChannelThreshold(m_spiCfg.sclkCh, m_spiCfg.effectiveSclkThresh(),
                             0.5 * qMax(0.0, m_spiCfg.hysteresisV), sclkPrefix, sclkCol, true);

        if (m_spiCfg.perChannelThreshold) {
            if (m_spiCfg.hasMosi() && m_spiCfg.mosiCh < nch && m_spiCfg.mosiCh != m_spiCfg.sclkCh) {
                drawChannelThreshold(m_spiCfg.mosiCh, m_spiCfg.effectiveMosiThresh(), 0.0,
                                     QStringLiteral("MOSI Thr"), m_model->channelInfo(m_spiCfg.mosiCh).color, false);
            }
            if (m_spiCfg.hasMiso() && m_spiCfg.misoCh < nch && m_spiCfg.misoCh != m_spiCfg.sclkCh) {
                drawChannelThreshold(m_spiCfg.misoCh, m_spiCfg.effectiveMisoThresh(), 0.0,
                                     QStringLiteral("MISO Thr"), m_model->channelInfo(m_spiCfg.misoCh).color, false);
            }
            if (m_spiCfg.hasCs() && m_spiCfg.csCh < nch && m_spiCfg.csCh != m_spiCfg.sclkCh) {
                drawChannelThreshold(m_spiCfg.csCh, m_spiCfg.effectiveCsThresh(), 0.0,
                                     QStringLiteral("CS Thr"), m_model->channelInfo(m_spiCfg.csCh).color, false);
            }
        }
    }

    if (!m_spiCfg.showBusOverlay) {
        p.restore();
        return;
    }

    if (m_spiResult.overviewTooCoarse) {
        const QRect warnRect(r.left() + 8, r.bottom() - 24, qMin(460, r.width() - 16), 20);
        p.setPen(QColor(0x6B, 0x51, 0x20));
        p.setBrush(QColor(0x16, 0x18, 0x1F, 225));
        p.drawRoundedRect(warnRect, 2, 2);
        QFont f = p.font();
        f.setPointSize(8);
        p.setFont(f);
        p.setPen(QColor(0xF0, 0xAD, 0x4E));
        p.drawText(warnRect.adjusted(8, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft,
                   QStringLiteral("概览降采样区间不解码，请放大至 1:1 采样窗口或点击「全记录后台解码」"));
        p.restore();
        return;
    }

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    if (winSpanMs <= 0.0) {
        p.restore();
        return;
    }
    const double winStartMs = winEndMs - winSpanMs;
    auto timeToX = [&](double tMs) -> double {
        return double(r.left()) + (tMs - winStartMs) / winSpanMs * double(qMax(1, r.width() - 1));
    };

    struct SpiTrackInfo {
        bool isMosi;
        QString tag;
    };
    QVector<SpiTrackInfo> tracks;
    if (m_spiCfg.hasMosi()) tracks.append({true, QStringLiteral("MOSI")});
    if (m_spiCfg.hasMiso()) tracks.append({false, QStringLiteral("MISO")});
    if (tracks.isEmpty()) {
        p.restore();
        return;
    }

    const int trackH = 20;
    const int gap = 2;
    const int busCount = tracks.size();

    QFont f = p.font();
    f.setPointSize(8);
    p.setFont(f);
    const QFontMetrics fm = p.fontMetrics();
    int maxTagW = 0;
    for (const auto &tr : tracks)
        maxTagW = qMax(maxTagW, fm.horizontalAdvance(tr.tag) + 10);
    const int contentLeft = r.left() + maxTagW + 4;

    const quint64 nWords = m_spiResult.wordCount();
    const quint64 nTxs = m_spiResult.transactionCount();
    const double padMs = qMax(m_spiResult.maxWordDurationMs, qMax(0.05, winSpanMs * 0.10));
    auto lowerBoundWord = [&](double targetMs) -> quint64 {
        if (m_spiResult.store)
            return m_spiResult.store->lowerBoundWordByTime(targetMs);
        auto it = std::lower_bound(
            m_spiResult.words.cbegin(), m_spiResult.words.cend(), targetMs,
            [](const SpiDecodedWord &w, double target) { return w.startTimeMs < target; });
        return quint64(it - m_spiResult.words.cbegin());
    };
    auto lowerBoundTxByEnd = [&](double targetMs) -> quint64 {
        if (m_spiResult.store)
            return m_spiResult.store->lowerBoundTxByEndTime(targetMs);
        auto it = std::lower_bound(
            m_spiResult.transactions.cbegin(), m_spiResult.transactions.cend(), targetMs,
            [](const SpiDecodedTransaction &tx, double target) { return tx.endTimeMs < target; });
        return quint64(it - m_spiResult.transactions.cbegin());
    };
    auto anyTxErrorInRange = [&](quint64 lo, quint64 hi) -> bool {
        if (lo >= hi || lo >= nTxs) return false;
        const quint64 end = qMin(hi, nTxs);
        if (m_spiResult.store)
            return m_spiResult.store->anyTxErrorInRange(lo, end);
        for (quint64 k = lo; k < end; ++k) {
            if (m_spiResult.transactions.at(int(k)).hasError()) return true;
        }
        return false;
    };

    const quint64 startWordIdx = lowerBoundWord(winStartMs - padMs);
    const quint64 startTxIdx = lowerBoundTxByEnd(winStartMs);

    for (int ti = 0; ti < busCount; ++ti) {
        const bool isMosi = tracks.at(ti).isMosi;
        const QString &busTag = tracks.at(ti).tag;
        const int yTop = r.bottom() - 4 - (busCount - ti) * trackH - (busCount - 1 - ti) * gap;
        if (yTop < r.top()) continue;

        p.fillRect(QRect(r.left(), yTop, r.width(), trackH), QColor(0x0B, 0x11, 0x1A, 205));
        p.setPen(QColor(0x22, 0x32, 0x46));
        p.drawLine(r.left(), yTop, r.right(), yTop);
        p.drawLine(r.left(), yTop + trackH, r.right(), yTop + trackH);

        QVector<quint64> visWords;
        visWords.reserve(142);
        for (quint64 i = startWordIdx; i < nWords; ++i) {
            const SpiDecodedWord w = m_spiResult.wordAt(i);
            if (w.startTimeMs > winEndMs) break;
            if (w.endTimeMs < winStartMs) continue;
            if (isMosi ? !w.hasMosi : !w.hasMiso) continue;
            visWords.append(i);
            if (visWords.size() > 140) break;
        }

        bool txMode = (visWords.size() > 140);
        if (!txMode && !visWords.isEmpty()) {
            double totalPx = 0.0;
            for (quint64 idx : visWords) {
                const SpiDecodedWord w = m_spiResult.wordAt(idx);
                const double x0 = qMax(double(contentLeft), timeToX(w.startTimeMs));
                const double x1 = qMin(double(r.right()), timeToX(w.endTimeMs));
                totalPx += qMax(0.0, x1 - x0);
            }
            txMode = (totalPx / visWords.size() < 22.0);
        }

        const QColor normBorder = isMosi ? QColor(0x39, 0xA5, 0xC8) : QColor(0x2D, 0xA8, 0x76);
        const QColor normFill   = isMosi ? QColor(0x16, 0x35, 0x4A, 230) : QColor(0x14, 0x3A, 0x2E, 230);
        const QColor normText   = isMosi ? QColor(0xEA, 0xF6, 0xFC) : QColor(0xE2, 0xFA, 0xEF);

        if (txMode) {
            p.setRenderHint(QPainter::Antialiasing, false);
            int lastDrawnX = -1000000;
            bool lastDrawnErr = false;
            const double invWidth = (r.width() > 1) ? (winSpanMs / double(r.width() - 1)) : 0.0;

            for (quint64 i = startTxIdx; i < nTxs; ) {
                const SpiDecodedTransaction tx = m_spiResult.transactionHeaderAt(i);
                if (tx.startTimeMs > winEndMs) break;
                if (tx.endTimeMs < winStartMs) { ++i; continue; }
                const double rawX1 = timeToX(tx.endTimeMs);
                if (rawX1 <= contentLeft) { ++i; continue; }
                const double x0 = qMax(double(contentLeft), timeToX(tx.startTimeMs));
                const double x1 = qMin(double(r.right()), rawX1);
                if (x1 <= x0) { ++i; continue; }
                const int ix0 = qRound(x0);
                const int boxW = qMax(4, qRound(x1 - x0));
                bool err = tx.hasError();
                bool sel = (m_selectedSpiWord >= 0 &&
                            m_selectedSpiWord >= tx.firstWordIdx &&
                            m_selectedSpiWord < tx.firstWordIdx + tx.wordCount);

                // O(W_px * log N) 像素桶二分跳跃 + 错误摘要位图保真标红
                quint64 nextI = i + 1ULL;
                if (nextI < nTxs && invWidth > 0.0) {
                    const SpiDecodedTransaction nxtTx = m_spiResult.transactionHeaderAt(nextI);
                    if (timeToX(nxtTx.startTimeMs) < double(ix0 + 2)) {
                        const double jumpMs = winStartMs + double(ix0 + 2 - r.left()) * invWidth;
                        const quint64 jumped = lowerBoundTxByEnd(jumpMs);
                        if (jumped > nextI) {
                            if (!err && anyTxErrorInRange(nextI, jumped))
                                err = true;
                            if (!sel && m_selectedSpiWord >= 0 &&
                                m_selectedSpiWord >= tx.firstWordIdx) {
                                if (jumped >= nTxs) {
                                    sel = true;
                                } else {
                                    const SpiDecodedTransaction endTx = m_spiResult.transactionHeaderAt(jumped);
                                    if (m_selectedSpiWord < endTx.firstWordIdx)
                                        sel = true;
                                }
                            }
                            nextI = jumped;
                        }
                    }
                }

                if (!sel && ix0 < lastDrawnX + 2 && (!err || lastDrawnErr)) {
                    i = nextI;
                    continue;
                }
                lastDrawnX = ix0;
                lastDrawnErr = err;

                const QRect box(ix0, yTop + 1, boxW, trackH - 2);
                m_spiHits.append({tx.firstWordIdx, box});

                p.setPen(QPen(sel ? QColor(0xFF, 0xD1, 0x66) : (err ? QColor(0xF0, 0x54, 0x54) : normBorder),
                              sel ? 2.0 : 1.0));
                p.setBrush(err ? QColor(0x52, 0x1A, 0x20, 235) : normFill);
                if (boxW >= 8)
                    p.drawRoundedRect(box, 2, 2);
                else
                    p.drawRect(box);

                if (boxW >= 26) {
                    const QString summaryHex = m_spiResult.formatTxData(
                        i, isMosi, SerialDisplayRadix::Hex, m_spiCfg.wordBits, 32);
                    const QString txt = fm.elidedText(summaryHex, Qt::ElideRight, boxW - 8);
                    p.setPen(err ? QColor(0xFF, 0xD6, 0xD6) : normText);
                    p.drawText(box.adjusted(4, 0, -4, 0), Qt::AlignCenter, txt);
                }
                i = nextI;
            }
        } else {
            for (quint64 idx : visWords) {
                const SpiDecodedWord w = m_spiResult.wordAt(idx);
                const double rawX0 = timeToX(w.startTimeMs);
                const double rawX1 = timeToX(w.endTimeMs);
                if (rawX1 <= contentLeft) continue;
                const double x0 = qMax(double(contentLeft), rawX0);
                const double x1 = qMin(double(r.right()), rawX1);
                if (x1 <= x0) continue;
                const double boxW = qMax(5.0, x1 - x0);
                const QRect hitBox(qRound(x0), yTop, qMax(5, qRound(boxW)), trackH);
                if (idx < quint64(std::numeric_limits<int>::max()))
                    m_spiHits.append({int(idx), hitBox});

                const bool err = w.hasError();
                const bool sel = (m_selectedSpiWord >= 0 && idx == quint64(m_selectedSpiWord));
                p.setPen(QPen(sel ? QColor(0xFF, 0xD1, 0x66) : (err ? QColor(0xF0, 0x54, 0x54) : normBorder),
                              sel ? 2.0 : 1.0));
                p.setBrush(err ? QColor(0x52, 0x1A, 0x20, 235) : normFill);

                const double yt = yTop + 1.5;
                const double yb = yTop + trackH - 1.5;
                const double ym = 0.5 * (yt + yb);
                if (boxW >= 11.0) {
                    const double c = qMin(5.0, boxW * 0.22);
                    QPolygonF hex;
                    hex << QPointF(x0, ym) << QPointF(x0 + c, yt)
                        << QPointF(x0 + boxW - c, yt) << QPointF(x0 + boxW, ym)
                        << QPointF(x0 + boxW - c, yb) << QPointF(x0 + c, yb);
                    p.setRenderHint(QPainter::Antialiasing, true);
                    p.drawPolygon(hex);
                    p.setRenderHint(QPainter::Antialiasing, false);
                } else {
                    p.drawRect(QRectF(x0, yt, boxW, yb - yt));
                }

                if (boxW >= 20.0) {
                    QString label = isMosi
                        ? w.formatMosi(m_spiCfg.radix, m_spiCfg.wordBits)
                        : w.formatMiso(m_spiCfg.radix, m_spiCfg.wordBits);
                    if (w.incompleteWord) label += QStringLiteral("!");
                    else if (w.clkGlitchWarning) label += QStringLiteral("*");
                    const QString txt = fm.elidedText(label, Qt::ElideRight, int(boxW) - 8);
                    p.setPen(err ? QColor(0xFF, 0xD6, 0xD6) : normText);
                    p.drawText(QRectF(x0 + 4, yt, boxW - 8, yb - yt), Qt::AlignCenter, txt);
                }
            }
        }

        const QRect tagBox(r.left() + 2, yTop + 2, maxTagW, trackH - 4);
        p.setPen(normBorder);
        p.setBrush(QColor(0x0D, 0x13, 0x1D, 235));
        p.drawRoundedRect(tagBox, 2, 2);
        p.setPen(normText);
        p.drawText(tagBox, Qt::AlignCenter, busTag);
    }

    p.restore();
}

// ============================================================================
// Flagship Features: Mask Pass/Fail Limit Testing, On-Trace Measurement Callouts,
// and Empty-Canvas Welcome / Demo Launch Overlay
// ============================================================================

QVector<double> WaveformWidget::extractVisibleChannelSamples(int ch, const QRect &,
                                                             double &outFirstTimeMs, double &outDtMs) const
{
    QVector<double> vals;
    double baseMs = 0.0, rate = 0.0;
    if (!extractSourceSeriesForSnap(ch, vals, baseMs, rate) || vals.size() < 2 || rate <= 0.0) {
        outFirstTimeMs = 0.0;
        outDtMs = 0.0;
        return {};
    }
    outFirstTimeMs = baseMs;
    outDtMs = 1000.0 / rate;
    return vals;
}

bool WaveformWidget::buildAutoMask(int sourceCh, double tolXDiv, double tolYDiv)
{
    if (!m_model) return false;
    const int ch = (sourceCh >= 0 && sourceCh < m_model->numChannels()) ? sourceCh : qBound(0, m_focusChannel, m_model->numChannels() - 1);
    const QRect pr = mainPlotRect();
    if (!pr.isValid() || pr.width() < 32) return false;

    double firstMs = 0.0, dtMs = 0.0;
    const QVector<double> vals = extractVisibleChannelSamples(ch, pr, firstMs, dtMs);
    if (vals.size() < 4 || dtMs <= 0.0) return false;

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    if (winSpanMs <= 0.0) return false;

    constexpr int kBins = 256;
    QVector<double> binMin(kBins, std::numeric_limits<double>::infinity());
    QVector<double> binMax(kBins, -std::numeric_limits<double>::infinity());
    QVector<bool> binHas(kBins, false);

    for (int i = 0; i < vals.size(); ++i) {
        const double t = firstMs + double(i) * dtMs;
        const double ratio = (t - winStartMs) / winSpanMs;
        const int b = int(std::floor(ratio * double(kBins)));
        if (b < 0 || b >= kBins) continue;
        const double v = vals.at(i);
        if (!std::isfinite(v)) continue;
        binMin[b] = qMin(binMin[b], v);
        binMax[b] = qMax(binMax[b], v);
        binHas[b] = true;
    }

    // Fill any empty bins by nearest neighbor
    double lastLo = vals.first(), lastHi = vals.first();
    for (int b = 0; b < kBins; ++b) {
        if (binHas[b]) { lastLo = binMin[b]; lastHi = binMax[b]; break; }
    }
    for (int b = 0; b < kBins; ++b) {
        if (binHas[b]) { lastLo = binMin[b]; lastHi = binMax[b]; }
        else { binMin[b] = lastLo; binMax[b] = lastHi; }
    }

    m_maskSourceCh = ch;
    m_maskTolXDiv = qBound(0.02, tolXDiv, 2.0);
    m_maskTolYDiv = qBound(0.02, tolYDiv, 3.0);
    const double vTol = effectiveVerticalScale(ch) * m_maskTolYDiv;
    const int xDilateBins = qBound(1, qRound((m_maskTolXDiv / 10.0) * double(kBins)), 32);

    m_maskUpperV.resize(kBins);
    m_maskLowerV.resize(kBins);
    for (int b = 0; b < kBins; ++b) {
        double hi = binMax[b];
        double lo = binMin[b];
        for (int k = qMax(0, b - xDilateBins); k <= qMin(kBins - 1, b + xDilateBins); ++k) {
            hi = qMax(hi, binMax[k]);
            lo = qMin(lo, binMin[k]);
        }
        m_maskUpperV[b] = hi + vTol;
        m_maskLowerV[b] = lo - vTol;
    }

    m_maskEnabled = true;
    clearPersistence();
    resetMaskStats();
    evaluateMaskLatestFrame();
    update();
    return true;
}

void WaveformWidget::setMaskTestEnabled(bool enabled)
{
    if (enabled && m_maskUpperV.isEmpty()) {
        buildAutoMask(m_focusChannel, m_maskTolXDiv, m_maskTolYDiv);
        return;
    }
    if (m_maskEnabled == enabled) return;
    m_maskEnabled = enabled;
    update();
}

void WaveformWidget::resetMaskStats()
{
    m_maskTestedFrames = 0;
    m_maskFailedFrames = 0;
    m_maskFailedPoints = 0;
    m_maskLastEvalSeq = 0;
    m_maskViolationNormPts.clear();
    update();
}

WaveformWidget::MaskTestStats WaveformWidget::maskTestStats() const
{
    MaskTestStats st;
    st.enabled = isMaskTestEnabled();
    st.sourceChannel = m_maskSourceCh;
    st.tolXDiv = m_maskTolXDiv;
    st.tolYDiv = m_maskTolYDiv;
    st.stopOnViolation = m_maskStopOnFail;
    st.testedFrames = m_maskTestedFrames;
    st.failedFrames = m_maskFailedFrames;
    st.failedPoints = m_maskFailedPoints;
    return st;
}

void WaveformWidget::evaluateMaskLatestFrame()
{
    if (!isMaskTestEnabled() || !m_model) return;
    const quint64 seq = m_model->dataVersion() ^ (m_model->totalPushed() << 16);
    if (seq != 0 && seq == m_maskLastEvalSeq) return;
    m_maskLastEvalSeq = seq;

    double firstMs = 0.0, dtMs = 0.0;
    const QVector<double> vals = extractVisibleChannelSamples(m_maskSourceCh, mainPlotRect(), firstMs, dtMs);
    if (vals.size() < 4 || dtMs <= 0.0) return;

    double winEndMs = 0.0, winSpanMs = 0.0;
    effectiveWindowBounds(winEndMs, winSpanMs, false);
    const double winStartMs = winEndMs - winSpanMs;
    if (winSpanMs <= 0.0) return;

    const int kBins = m_maskUpperV.size();
    quint64 viols = 0;
    QVector<QPointF> frameViolations;
    for (int i = 0; i < vals.size(); ++i) {
        const double t = firstMs + double(i) * dtMs;
        const double ratio = (t - winStartMs) / winSpanMs;
        const int b = int(std::floor(ratio * double(kBins)));
        if (b < 0 || b >= kBins) continue;
        const double v = vals.at(i);
        if (v > m_maskUpperV.at(b) || v < m_maskLowerV.at(b)) {
            ++viols;
            if (frameViolations.size() < 28)
                frameViolations.append(QPointF(qBound(0.0, ratio, 1.0), v));
        }
    }

    ++m_maskTestedFrames;
    if (viols > 0) {
        m_maskViolationNormPts = std::move(frameViolations);
        ++m_maskFailedFrames;
        m_maskFailedPoints += viols;
        emit maskViolationDetected(m_maskSourceCh, m_maskFailedFrames, m_maskFailedPoints);
    }
}

void WaveformWidget::drawMaskOverlay(QPainter &p, const QRect &r)
{
    if (!isMaskTestEnabled() || r.width() < 32 || r.height() < 32) return;
    const int kBins = m_maskUpperV.size();
    if (kBins < 4) return;

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);

    QPolygonF upperPoly, lowerPoly;
    QPolygonF upperLine, lowerLine;
    upperPoly.reserve(kBins + 2);
    lowerPoly.reserve(kBins + 2);
    upperPoly << QPointF(r.left(), r.top());
    lowerPoly << QPointF(r.left(), r.bottom());

    for (int b = 0; b < kBins; ++b) {
        const double x = r.left() + (double(b) / double(kBins - 1)) * double(r.width());
        const double yUp = qBound<double>(r.top(), voltageToYForChannel(m_maskSourceCh, m_maskUpperV.at(b), r), r.bottom());
        const double yLo = qBound<double>(r.top(), voltageToYForChannel(m_maskSourceCh, m_maskLowerV.at(b), r), r.bottom());
        upperPoly << QPointF(x, yUp);
        lowerPoly << QPointF(x, yLo);
        upperLine << QPointF(x, yUp);
        lowerLine << QPointF(x, yLo);
    }
    upperPoly << QPointF(r.right(), r.top());
    lowerPoly << QPointF(r.right(), r.bottom());

    // Forbidden zone tint
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0xEF, 0x44, 0x44, 26));
    p.drawPolygon(upperPoly);
    p.drawPolygon(lowerPoly);

    // Mask boundary lines
    p.setPen(QPen(QColor(0xF8, 0x71, 0x71, 180), 1.1, Qt::DashLine));
    p.setBrush(Qt::NoBrush);
    p.drawPolyline(upperLine);
    p.drawPolyline(lowerLine);

    // Violation collision markers
    if (!m_maskViolationNormPts.isEmpty()) {
        p.setPen(QPen(QColor(0xFF, 0x4D, 0x4F), 1.6));
        p.setBrush(QColor(0xFF, 0x4D, 0x4F, 95));
        for (const QPointF &vp : m_maskViolationNormPts) {
            const double vx = r.left() + vp.x() * double(r.width());
            const double vy = qBound<double>(r.top() + 3, voltageToYForChannel(m_maskSourceCh, vp.y(), r), r.bottom() - 3);
            p.drawEllipse(QPointF(vx, vy), 4.2, 4.2);
        }
    }

    // Compact Mask Pass/Fail HUD badge at top-left of graticule
    const bool allPass = (m_maskFailedFrames == 0);
    const quint64 passed = (m_maskTestedFrames >= m_maskFailedFrames)
        ? (m_maskTestedFrames - m_maskFailedFrames) : 0;
    const double rate = (m_maskTestedFrames > 0) ? (100.0 * double(passed) / double(m_maskTestedFrames)) : 100.0;
    const QString statusTxt = allPass
        ? QStringLiteral("MASK PASS  %1% (%2/%3)").arg(rate, 0, 'f', 1).arg(passed).arg(m_maskTestedFrames)
        : QStringLiteral("MASK FAIL  越界 %1 帧 (%2 点)").arg(m_maskFailedFrames).arg(m_maskFailedPoints);

    QFont f(QStringLiteral("Consolas"));
    f.setPixelSize(11);
    f.setBold(true);
    p.setFont(f);
    const int bw = p.fontMetrics().horizontalAdvance(statusTxt) + 18;
    const QRect hud(r.left() + 8, r.top() + 8, bw, 21);
    m_maskBadgeHitRect = hud;
    p.setPen(QPen(allPass ? QColor(0x10, 0xB9, 0x81, 185) : QColor(0xEF, 0x44, 0x44, 215), 1.0));
    p.setBrush(allPass ? QColor(0x06, 0x28, 0x1E, 225) : QColor(0x36, 0x0E, 0x14, 232));
    p.drawRoundedRect(hud, 4, 4);
    p.setPen(allPass ? QColor(0x6E, 0xE7, 0xB7) : QColor(0xFC, 0xA5, 0xA5));
    p.drawText(hud, Qt::AlignCenter, statusTxt);
    p.restore();
}

void WaveformWidget::setMeasurementCallout(int channel, MeasureMetric metric, bool enabled)
{
    m_calloutEnabled = enabled;
    m_calloutCh = channel;
    m_calloutMetric = metric;
    update();
}

void WaveformWidget::clearMeasurementCallout()
{
    if (!m_calloutEnabled) return;
    m_calloutEnabled = false;
    update();
}

void WaveformWidget::drawMeasurementCallout(QPainter &p, const QRect &r)
{
    if (!m_calloutEnabled || !m_model || r.width() < 60 || r.height() < 60) return;
    if (m_calloutCh < 0 || m_calloutCh >= m_model->numChannels()) return;
    if (!analogTraceVisible(m_calloutCh)) return;

    double firstMs = 0.0, dtMs = 0.0;
    const QVector<double> vals = extractVisibleChannelSamples(m_calloutCh, r, firstMs, dtMs);
    if (vals.size() < 8 || dtMs <= 0.0) return;

    const double rateHz = 1000.0 / dtMs;
    const ScopeMeasureResult mr = ScopeDsp::measureChannel(vals, rateHz);
    if (!mr.valid) return;

    const QString unit = sourceUnit(m_calloutCh);
    const QColor chCol = sourceColor(m_calloutCh);
    const QColor guideCol(0x38, 0xBD, 0xF8);

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    QFont font(QStringLiteral("Consolas"));
    font.setPixelSize(11);
    font.setBold(true);
    p.setFont(font);

    auto drawFloatingTag = [&](double cx, double cy, const QString &text) {
        const int tw = p.fontMetrics().horizontalAdvance(text) + 16;
        const int th = 20;
        const int tx = qBound(r.left() + 6, int(std::round(cx - tw * 0.5)), r.right() - tw - 6);
        const int ty = qBound(r.top() + 6, int(std::round(cy - th * 0.5)), r.bottom() - th - 6);
        const QRect box(tx, ty, tw, th);
        p.setPen(QPen(guideCol, 1.1));
        p.setBrush(QColor(0x09, 0x14, 0x22, 238));
        p.drawRoundedRect(box, 4, 4);
        p.setPen(QColor(0xF0, 0xF9, 0xFF));
        p.drawText(box, Qt::AlignCenter, text);
    };

    // Case A: Vertical amplitude callouts (Vpp, Max, Min, Mean, Rms, AcRms, Overshoot)
    if (m_calloutMetric == MeasureMetric::Vpp || m_calloutMetric == MeasureMetric::Max ||
        m_calloutMetric == MeasureMetric::Min || m_calloutMetric == MeasureMetric::Mean ||
        m_calloutMetric == MeasureMetric::Rms || m_calloutMetric == MeasureMetric::AcRms ||
        m_calloutMetric == MeasureMetric::Overshoot) {
        double vHi = mr.maxV;
        double vLo = mr.minV;
        bool singleLine = false;
        if (m_calloutMetric == MeasureMetric::Max) { singleLine = true; vHi = mr.maxV; }
        else if (m_calloutMetric == MeasureMetric::Min) { singleLine = true; vHi = mr.minV; }
        else if (m_calloutMetric == MeasureMetric::Mean) { singleLine = true; vHi = mr.meanV; }
        else if (m_calloutMetric == MeasureMetric::Rms) { singleLine = true; vHi = mr.rmsV; }
        else if (m_calloutMetric == MeasureMetric::Overshoot) { vHi = mr.maxV; vLo = mr.vTop; }

        const double yHi = qBound<double>(r.top(), voltageToYForChannel(m_calloutCh, vHi, r), r.bottom());
        p.setPen(QPen(QColor(guideCol.red(), guideCol.green(), guideCol.blue(), 175), 1.1, Qt::DashLine));
        p.drawLine(QPointF(r.left(), yHi), QPointF(r.right(), yHi));

        bool ok = false;
        const double mVal = mr.metricValue(m_calloutMetric, &ok);
        const QString valTxt = (m_calloutMetric == MeasureMetric::Overshoot)
            ? QStringLiteral("%1%").arg(mVal, 0, 'f', 2)
            : ScopeDsp::formatSiValue(mVal, unit, 4);
        const QString tag = QStringLiteral("%1 %2 = %3")
            .arg(formatAnalogChannelLabel(m_calloutCh), ScopeDsp::metricName(m_calloutMetric), valTxt);

        if (!singleLine) {
            const double yLo = qBound<double>(r.top(), voltageToYForChannel(m_calloutCh, vLo, r), r.bottom());
            p.drawLine(QPointF(r.left(), yLo), QPointF(r.right(), yLo));
            const double ax = r.left() + r.width() * 0.72;
            p.setPen(QPen(chCol, 1.5));
            p.drawLine(QPointF(ax, yHi), QPointF(ax, yLo));
            p.setBrush(chCol);
            p.drawEllipse(QPointF(ax, yHi), 2.8, 2.8);
            p.drawEllipse(QPointF(ax, yLo), 2.8, 2.8);
            drawFloatingTag(ax, 0.5 * (yHi + yLo), tag);
        } else {
            drawFloatingTag(r.left() + r.width() * 0.72, yHi - 14.0, tag);
        }
        p.restore();
        return;
    }

    // Case B: RiseTime / FallTime (10% .. 90% edge callout)
    if (m_calloutMetric == MeasureMetric::RiseTime || m_calloutMetric == MeasureMetric::FallTime) {
        const bool rising = (m_calloutMetric == MeasureMetric::RiseTime);
        const double amp = mr.vTop - mr.vBase;
        if (amp > 1e-9) {
            const double v10 = mr.vBase + 0.10 * amp;
            const double v90 = mr.vBase + 0.90 * amp;
            int idxA = -1, idxB = -1;
            const int center = vals.size() / 2;
            int bestDist = std::numeric_limits<int>::max();
            for (int i = 1; i < vals.size(); ++i) {
                if (rising) {
                    if (vals[i - 1] <= v10 && vals[i] > v10) {
                        for (int j = i; j < qMin(vals.size(), i + vals.size() / 2); ++j) {
                            if (vals[j] >= v90) {
                                const int dist = std::abs(i - center);
                                if (dist < bestDist) { bestDist = dist; idxA = i; idxB = j; }
                                break;
                            }
                        }
                    }
                } else {
                    if (vals[i - 1] >= v90 && vals[i] < v90) {
                        for (int j = i; j < qMin(vals.size(), i + vals.size() / 2); ++j) {
                            if (vals[j] <= v10) {
                                const int dist = std::abs(i - center);
                                if (dist < bestDist) { bestDist = dist; idxA = i; idxB = j; }
                                break;
                            }
                        }
                    }
                }
            }
            if (idxA >= 0 && idxB >= idxA) {
                const double xA = timeMsToX(firstMs + double(idxA) * dtMs, r);
                const double xB = timeMsToX(firstMs + double(idxB) * dtMs, r);
                const double y10 = qBound<double>(r.top(), voltageToYForChannel(m_calloutCh, v10, r), r.bottom());
                const double y90 = qBound<double>(r.top(), voltageToYForChannel(m_calloutCh, v90, r), r.bottom());
                p.setPen(QPen(QColor(guideCol.red(), guideCol.green(), guideCol.blue(), 150), 1.0, Qt::DotLine));
                p.drawLine(QPointF(r.left(), y10), QPointF(r.right(), y10));
                p.drawLine(QPointF(r.left(), y90), QPointF(r.right(), y90));
                p.setPen(QPen(QColor(0xFB, 0xBF, 0x24, 195), 1.2, Qt::DashLine));
                p.drawLine(QPointF(xA, r.top()), QPointF(xA, r.bottom()));
                p.drawLine(QPointF(xB, r.top()), QPointF(xB, r.bottom()));
                p.setBrush(QColor(0xFB, 0xBF, 0x24));
                p.drawEllipse(QPointF(xA, rising ? y10 : y90), 3.2, 3.2);
                p.drawEllipse(QPointF(xB, rising ? y90 : y10), 3.2, 3.2);
                bool ok = false;
                const double sec = mr.metricValue(m_calloutMetric, &ok);
                const QString tag = QStringLiteral("%1 (10%-90%) = %2")
                    .arg(ScopeDsp::metricName(m_calloutMetric),
                         ok ? ScopeDsp::formatSiValue(sec, QStringLiteral("s"), 4) : QStringLiteral("—"));
                drawFloatingTag(0.5 * (xA + xB), qMax(double(r.top() + 22), qMin(y10, y90) - 18.0), tag);
                p.restore();
                return;
            }
        }
    }

    // Case C: Timing / Period / Frequency / Width / Duty (50% mid-threshold crossings)
    {
        const double vMid = 0.5 * (mr.vTop + mr.vBase);
        QVector<int> risingCrossings;
        int fallingAfterFirst = -1;
        for (int i = 1; i < vals.size(); ++i) {
            if (vals[i - 1] < vMid && vals[i] >= vMid) {
                risingCrossings.append(i);
                if (risingCrossings.size() >= 2) break;
            } else if (risingCrossings.size() == 1 && fallingAfterFirst < 0 &&
                       vals[i - 1] >= vMid && vals[i] < vMid) {
                fallingAfterFirst = i;
            }
        }
        if (!risingCrossings.isEmpty()) {
            const int i0 = risingCrossings.first();
            const int i1 = (m_calloutMetric == MeasureMetric::PosWidth && fallingAfterFirst > i0)
                ? fallingAfterFirst
                : (risingCrossings.size() >= 2 ? risingCrossings.at(1) : qMin(vals.size() - 1, i0 + 1));
            const double x0 = timeMsToX(firstMs + double(i0) * dtMs, r);
            const double x1 = timeMsToX(firstMs + double(i1) * dtMs, r);
            const double yMid = qBound<double>(r.top(), voltageToYForChannel(m_calloutCh, vMid, r), r.bottom());
            p.setPen(QPen(QColor(guideCol.red(), guideCol.green(), guideCol.blue(), 190), 1.2, Qt::DashLine));
            p.drawLine(QPointF(x0, r.top()), QPointF(x0, r.bottom()));
            p.drawLine(QPointF(x1, r.top()), QPointF(x1, r.bottom()));
            p.setPen(QPen(chCol, 1.5));
            p.drawLine(QPointF(x0, yMid), QPointF(x1, yMid));
            p.setBrush(chCol);
            p.drawEllipse(QPointF(x0, yMid), 3.0, 3.0);
            p.drawEllipse(QPointF(x1, yMid), 3.0, 3.0);

            bool ok = false;
            const double mv = mr.metricValue(m_calloutMetric, &ok);
            const QString valStr = (m_calloutMetric == MeasureMetric::Freq)
                ? ScopeDsp::formatSiValue(mv, QStringLiteral("Hz"), 4)
                : (m_calloutMetric == MeasureMetric::Duty
                       ? QStringLiteral("%1%").arg(mv, 0, 'f', 2)
                       : ScopeDsp::formatSiValue(mv, QStringLiteral("s"), 4));
            drawFloatingTag(0.5 * (x0 + x1), yMid - 20.0,
                            QStringLiteral("%1 = %2").arg(ScopeDsp::metricName(m_calloutMetric), valStr));
        }
    }
    p.restore();
}

void WaveformWidget::drawEmptyStateOverlay(QPainter &p, const QRect &r)
{
    if (m_recordReplay || !m_model || m_model->isRunning() || m_demoBannerActive)
        return;
    if (r.width() < 340 || r.height() < 160)
        return;

    // Check if any enabled visible channel already has waveform samples
    if (m_model->completedCapture().received || m_model->capturePreview().received)
        return;
    for (int ch = 0; ch < qMin(m_model->numChannels(), 32); ++ch) {
        if (!analogTraceVisible(ch)) continue;
        const auto &cd = m_model->channelInfo(ch);
        if (!cd.samples.isEmpty() || (cd.ring && cd.ring->available() > 0))
            return;
    }

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);

    const int cardW = qMin(410, r.width() - 36);
    const int cardH = 112;
    const QRect card(r.center().x() - cardW / 2, r.center().y() - cardH / 2, cardW, cardH);

    p.setPen(QPen(QColor(0x28, 0x43, 0x62, 195), 1.0));
    p.setBrush(QColor(0x09, 0x11, 0x1D, 224));
    p.drawRoundedRect(card, 8, 8);

    QFont titleF(QStringLiteral("Microsoft YaHei UI"));
    titleF.setPixelSize(13);
    titleF.setBold(true);
    p.setFont(titleF);
    p.setPen(QColor(0xE2, 0xEB, 0xF5));
    p.drawText(QRect(card.left() + 16, card.top() + 13, card.width() - 32, 20),
               Qt::AlignCenter, QStringLiteral("待机 · 尚未接入实时信号"));

    QFont subF(QStringLiteral("Microsoft YaHei UI"));
    subF.setPixelSize(11);
    p.setFont(subF);
    p.setPen(QColor(0x88, 0xA2, 0xBD));
    p.drawText(QRect(card.left() + 16, card.top() + 36, card.width() - 32, 20),
               Qt::AlignCenter, QStringLiteral("连接设备采集、打开 .tdms / .csv 回放，或直接体验内置混合信号源"));

    const int btnW = 216;
    const int btnH = 28;
    m_demoStartHitRect = QRect(card.center().x() - btnW / 2, card.bottom() - btnH - 13, btnW, btnH);
    p.setPen(QPen(QColor(0x38, 0xBD, 0xF8), 1.2));
    QLinearGradient btnGrad(m_demoStartHitRect.topLeft(), m_demoStartHitRect.bottomLeft());
    btnGrad.setColorAt(0.0, QColor(0x13, 0x45, 0x63));
    btnGrad.setColorAt(1.0, QColor(0x0E, 0x31, 0x4A));
    p.setBrush(btnGrad);
    p.drawRoundedRect(m_demoStartHitRect, 5, 5);

    titleF.setPixelSize(12);
    p.setFont(titleF);
    p.setPen(QColor(0xF0, 0xF9, 0xFF));
    p.drawText(m_demoStartHitRect, Qt::AlignCenter, QStringLiteral("▶ 启动内置仿真信号源 (Demo)"));

    p.restore();
}
