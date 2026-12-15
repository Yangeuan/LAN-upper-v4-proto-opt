#ifndef WAVEFORMWIDGET_H
#define WAVEFORMWIDGET_H

#include "scope_cursor.h"
#include "scope_dsp.h"
#include "serial_decoder.h"
#include "bus_protocol_decoders.h"
#include "spi_decoder.h"
#include "smb_record_reader.h"
#include "waveformmodel.h"

#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QLine>
#include <QList>
#include <QPixmap>
#include <QVector>
#include <QWidget>
#include <array>
#include <memory>

class WaveformModel;
class QPainter;
class QWheelEvent;

class WaveformWidget : public QWidget
{
    Q_OBJECT
public:
    enum CursorMode { CursorOff = 0, CursorX, CursorY, CursorAll, CursorTrack };
    enum ChannelLabelMode {
        ChannelLabelBoth = 0,     // 名称 + CH 号（默认）
        ChannelLabelNameOnly = 1, // 仅显示名称（无自定义名时回退 CHn）
        ChannelLabelChOnly = 2    // 仅显示 CH 号
    };
    enum class MeasureRange { Recent, View, Cursors, Whole, Overview };
    struct PointRange { quint64 first = 0, end = 0; };

    explicit WaveformWidget(WaveformModel *model, QWidget *parent = nullptr);

    // ---- 时基 / 垂直档位 ----
    void setTimeScaleMs(double ms);
    void showCaptureStart();
    void fitReplayToWindow();
    void followLiveEdge();
    double timeScaleMs() const { return m_timeScaleMs; }
    void setTimeScale(double ms) { setTimeScaleMs(ms); }
    void setVerticalScale(double voltPerDiv);
    double verticalScale() const { return m_voltPerDiv; }
    void setTimeOffsetMs(double offsetMs);
    double timeOffsetMs() const { return m_timeOffsetMs; }
    double horizontalPositionMs() const;
    void setHorizontalPositionMs(double posMs);
    void setVerticalOffsetV(double offsetV);
    double verticalOffsetV() const { return m_verticalOffsetV; }
    void setView(double timeScaleMs, double voltPerDiv, double timeOffsetMs, double voltageOffsetV);

    // ---- 每通道垂直控制与焦点通道 ----
    void setPerChannelVertical(bool enabled);
    bool perChannelVertical() const { return m_perChannelVertical; }
    void setFocusChannel(int ch);
    int focusChannel() const { return m_focusChannel; }
    double effectiveVerticalScale(int ch) const;
    double effectiveVerticalOffset(int ch) const;

    // ---- 局部放大 / 余晖 / 绘制 / XY / 跟踪源 ----
    void setZoomEnabled(bool enabled);
    bool zoomEnabled() const { return m_zoomEnabled; }
    void setZoomFactor(double factor);
    double zoomFactor() const { return m_zoomFactor; }
    void setTraceRenderMode(TraceRenderMode mode);
    TraceRenderMode traceRenderMode() const { return m_traceRenderMode; }
    void setPhosphorGradingEnabled(bool enabled);
    bool phosphorGradingEnabled() const { return m_phosphorGrading; }
    void setPersistenceMs(int ms);
    int persistenceMs() const { return m_persistenceMs; }
    void clearPersistence();
    void clearOfflineCondCache() { m_offlineCondCache.clear(); }
    int offlineCondCacheCount() const { return m_offlineCondCache.size(); }
    bool offlineCondCacheKeyMatches(int ch, quint64 dataVersion, int bwLimitHz) const;
    void setXyMode(bool enabled, int chX = 0, int chY = 1);
    bool xyEnabled() const { return m_xyEnabled; }
    int xyChannelX() const { return m_xyChX; }
    int xyChannelY() const { return m_xyChY; }
    void setTrackChannel(int ch);
    int trackChannel() const { return m_trackChannel; }
    void setRollActive(bool roll) { if (m_rollActive != roll) { m_rollActive = roll; update(); } }

    void setReplayRecord(std::shared_ptr<const SmbReplayRecording> record, bool replayMode);
    void updateReplayRecordMetadata(std::shared_ptr<const SmbReplayRecording> record);
    const SmbReplayRecording *replayRecord() const { return m_replayRecord.get(); }
    std::shared_ptr<const SmbReplayRecording> replayRecordShared() const { return m_replayRecord; }
    bool isRecordReplay() const { return m_recordReplay; }
    const SmbReplayWindow &recordWindow() const { return m_recordWindow; }
    const SmbReplayWindow &recordZoomWindow() const { return m_recordZoomWindow; }
    const SmbReplayWindow &effectiveRecordWindow(bool overview = false) const;
    const SmbReplayWindow &effectiveRecordWindowForRange(bool overview, double firstPt, double endPt) const;
    double recordTriggerMs() const { return m_recordTriggerMs; }
    double recordDurationMs() const { return m_recordDurationMs; }
    quint32 recordSampleRate() const { return m_recordSampleRate; }
    double dataRightEdgeMs() const;
    double visibleEndMs() const;
    double timelineDurationMs() const;
    double desiredHorizontalPositionMs() const { return m_desiredHPosMs; }
    void setTriggerReferenceRatio(double ratio);
    double triggerReferenceRatio() const { return m_trigRefRatio; }
    double referenceHorizontalPositionMs() const;
    void resetHorizontalPositionToZero();
    void resetHorizontalPositionToReference();
    void syncViewportToCapture();
    bool isUserDragging() const { return m_draggingPan || m_draggingT0 || m_draggingZoomOverview; }
    void setRecordWindow(SmbReplayWindow window);
    void setRecordZoomWindow(SmbReplayWindow window, quint64 firstPoint = 0, quint64 endPoint = 0);
    void setAbsoluteTimeMode(bool enabled);
    bool isAbsoluteTimeMode() const { return m_absoluteTimeMode; }
    bool canShowAbsoluteTime() const;
    bool hasRecordTimeline() const { return m_recordSampleRate != 0; }
    static quint64 recentMeasurePointCount(double rate);
    PointRange pointRange(MeasureRange range, quint64 end, double rate) const;
    PointRange pointRangeBetweenCursors(const CursorRef &startRef, const CursorRef &endRef,
                                        quint64 end, double rate) const;
    PointRange recordPointRange(MeasureRange range) const;
    PointRange recordPointRangeBetweenCursors(const CursorRef &startRef, const CursorRef &endRef) const;
    PointRange fullRecordPointRange() const;
    PointRange zoomRecordPointRange() const;
    QVector<double> visibleRecordPhysicalSamples(int ch, int maxPoints = 16384,
                                                 double *outRate = nullptr,
                                                 bool *outBucketed = nullptr,
                                                 bool contiguousOnly = false) const;
    void setSerialDecodeOverlay(const SerialDecoderConfig &cfg, const SerialDecodeResult &result);
    void setSelectedSerialFrame(int frameIndex);
    void setSpiDecodeOverlay(const SpiDecoderConfig &cfg, const SpiDecodeResult &result);
    void setSelectedSpiWord(int wordIndex);
    void setBusDecodeOverlay(ProtocolBusKind bus, bool enabled, bool showBusOverlay,
                             bool showThresholdLine, int chA, int chB,
                             double threshHiV, double threshLoV,
                             const BusDecodeResult &result);
    void setSelectedBusFrame(int frameIndex);
    void focusTimeRangeMs(double startMs, double endMs);

    // ---- 激活高亮 ----
    void setActive(bool active) { if (m_active != active) { m_active = active; update(); } }
    bool isActive() const { return m_active; }
    void setScreenNumber(int number) { m_screenNumber = number; }

    // ---- 光标模式与多组光标 ----
    void setCursorMode(CursorMode mode);
    void setCursorOverlayEnabled(bool enabled);
    bool cursorOverlayEnabled() const { return m_cursorOverlayEnabled; }
    CursorMode cursorMode() const { return static_cast<CursorMode>(activeCursorGroup().mode); }
    void refreshCursorReadouts();

    const CursorWorkspaceState &cursorState() const { return m_cursorState; }
    void setCursorState(const CursorWorkspaceState &state);
    int activeCursorGroupIndex() const { return m_cursorState.activeGroup; }
    void setActiveCursorGroupIndex(int index);
    int addCursorGroup();
    bool removeCursorGroup(int index);
    void setCursorGroupMode(int groupIdx, CursorMode mode);
    void setCursorGroupSources(int groupIdx, int srcA, int srcB, bool sameSource);
    void setCursorGroupLinkDelta(int groupIdx, bool linked);
    void setCursorAnchor(CursorAnchor anchor);
    void setTrackAllVisible(bool enabled);
    void setCursorReadoutCardVisible(bool visible);
    void pullActiveCursorsToView();
    bool snapActiveCursorGroup(CursorSnapTarget target, QString *statusOut = nullptr);
    void setCursorGroupValueX(int groupIdx, int cursorId, double val);
    void setCursorGroupValueY(int groupIdx, int cursorId, double val);
    QVector<CursorGroupReadout> cursorReadouts() const;
    CursorGroupReadout activeCursorReadout() const;
    QList<int> availableCursorSources() const;
    QVector<ActiveTimeCursorInfo> activeTimeCursors() const;
    bool resolveTimeCursor(const CursorRef &ref, ActiveTimeCursorInfo *outInfo = nullptr) const;
    CursorRef lastInteractedTimeCursor() const;
    CursorChannelSample sampleChannelAtTimeMs(int src, double tMs, bool computeSlopeAndT0 = true) const;
    QString formatTimeCursorLabel(const ActiveTimeCursorInfo &info, bool includeTz = true) const;
    void ensureDefaultTimeCursorEnabled();

    // ---- 通道显隐与标识显示 ----
    void setChannelVisible(int ch, bool visible);
    void setChannelMask(quint32 mask);
    quint32 channelMask() const { return m_channelMask; }
    QList<int> selectedChannels() const;
    void setChannelLabelMode(ChannelLabelMode mode);
    ChannelLabelMode channelLabelMode() const { return m_channelLabelMode; }
    void cycleChannelLabelMode();
    QString formatAnalogChannelLabel(int ch) const;
    QString formatSourceLabel(int src) const;
    QRect channelLabelModeRect() const { return m_labelModeRect; }
    QRect hBadgeRect() const { return m_hBadgeRect; }
    QRect vBadgeRect() const { return m_vBadgeRect; }

    // ---- 触发电平显示线 ----
    void setTriggerLevel(double v) { if (!m_recordReplay) { m_trigLevelV = v; update(); } }
    void setTriggerMarkersVisible(bool visible) { m_showTriggerMarkers = visible; update(); }
    void setTriggerLevelVisible(bool visible) { m_showTriggerLevel = visible; update(); }
    double triggerLevel() const { return m_trigLevelV; }
    void setTriggerLevelEditable(bool editable) {
        m_triggerLevelEditable = editable;
        if (!editable) m_draggingTrigLevel = false;
    }

    // ---- 旋钮驱动光标 ----
    void moveCursorX(int cursorId, double ratio);
    void moveCursorY(int cursorId, double ratio);
    void setCursorTimeUs(int cursorId, double timeUs);
    void setCursorVoltage(int cursorId, double volts);

    double cursorRatioX(int cursorId) const;
    double cursorRatioY(int cursorId) const;
    void   setCursorRatioX(int cursorId, double ratio);
    void   setCursorRatioY(int cursorId, double ratio);
    void restoreCursorRatios(const std::array<double, 2> &x, const std::array<double, 2> &y);
    void   setCursorPixelX(int cursorId, int x);
    void   setCursorPixelY(int cursorId, int y);

    static QMargins plotMargins();

    // ---- 模板越界合格判定 (Mask Limit Pass/Fail) ----
    struct MaskTestStats {
        bool enabled = false;
        int sourceChannel = 0;
        double tolXDiv = 0.15;
        double tolYDiv = 0.35;
        bool stopOnViolation = false;
        quint64 testedFrames = 0;
        quint64 failedFrames = 0;
        quint64 failedPoints = 0;
    };
    bool buildAutoMask(int sourceCh = -1, double tolXDiv = 0.15, double tolYDiv = 0.35);
    void setMaskTestEnabled(bool enabled);
    bool isMaskTestEnabled() const { return m_maskEnabled && !m_maskUpperV.isEmpty(); }
    void setMaskStopOnViolation(bool stopOnFail) { m_maskStopOnFail = stopOnFail; }
    bool maskStopOnViolation() const { return m_maskStopOnFail; }
    void resetMaskStats();
    MaskTestStats maskTestStats() const;

    // ---- 自动测量波形可视化标注 (On-Trace Measurement Callout) ----
    void setMeasurementCallout(int channel, MeasureMetric metric, bool enabled = true);
    void clearMeasurementCallout();
    bool hasMeasurementCallout() const { return m_calloutEnabled; }
    int calloutChannel() const { return m_calloutCh; }
    MeasureMetric calloutMetric() const { return m_calloutMetric; }

    void setDemoModeBannerState(bool demoActive) {
        if (m_demoBannerActive != demoActive) { m_demoBannerActive = demoActive; update(); }
    }

signals:
    void activated(WaveformWidget *widget);
    void titleDoubleClicked(WaveformWidget *widget);
    void triggerBadgeClicked();
    void triggerBadgePopupRequested(const QRect &globalAnchorRect);
    void axisScaleBadgeClicked(WaveformWidget *widget, bool focusVertical);
    void channelBadgeDoubleClicked(int ch);
    void channelBadgePopupRequested(int ch, const QRect &globalAnchorRect);
    void addChannelBadgeClicked(const QRect &globalAnchorRect);
    void startDemoRequested();
    void maskViolationDetected(int sourceCh, quint64 failedFrames, quint64 failedPoints);
    void focusChannelChanged(int ch);
    void zoomStateChanged(bool enabled, double factor);
    void t0ResetRequested();
    void cursorXChanged(int cursorId, double timeUs);
    void cursorYChanged(int cursorId, double voltage);
    void cursorModeChanged(int mode);
    void cursorStateChanged();
    void channelMaskChanged(quint32 mask);
    void channelLabelModeChanged(ChannelLabelMode mode);
    void cursorDragged(int cursorId, double ratioX, double ratioY);
    void trigLevelDragged(double volt);
    void viewChanged(double timeScaleMs, double voltPerDiv,
                     double timeOffsetMs, double voltageOffsetV);
    void userHorizontalPanFinished();
    void serialFrameClicked(int frameIndex);
    void spiWordClicked(int wordIndex);
    void busFrameClicked(int frameIndex);
protected:
    bool event(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    struct BaselineHit {
        int ch;
        QRect rect;
    };

    void drawGrid(QPainter &p, const QRect &r);
    void drawAxisLabels(QPainter &p, const QRect &r);
    void drawVerticalAxisLabels(QPainter &p, const QRect &r) const;
    bool analogTraceVisible(int ch) const;
    bool mathTraceVisible() const;
    bool referenceTraceVisible(int slot) const;
    bool serialDiffVisible() const;
    void drawTimeReference(QPainter &p, const QRect &r, bool interactive);
    void drawChannel(QPainter &p, const QRect &r, int ch, bool overview = false);
    void drawCapture(QPainter &p, const QRect &r, int ch, bool receiving, bool overview = false);
    void drawRecordChannel(QPainter &p, const QRect &r, int ch, bool overview = false);
    void drawIndexedChannel(QPainter &p, const QRect &r, int ch, bool overview = false);
    void drawSeriesTrace(QPainter &p, const QRect &r, const QVector<double> &vals,
                         int beginIdx, int endIdx, double firstIdxExact, double spanPts,
                         double vdiv, double voff, const QColor &color, bool overview,
                         const QVector<double> *envMin = nullptr,
                         const QVector<double> *envMax = nullptr);
    void drawMathAndRefs(QPainter &p, const QRect &r, bool overview = false);
    void drawXyPlot(QPainter &p, const QRect &r);
    void drawBaselineMarkers(QPainter &p, const QRect &r);
    void drawChannelBadges(QPainter &p);
    void drawMaskOverlay(QPainter &p, const QRect &r);
    void drawMeasurementCallout(QPainter &p, const QRect &r);
    void drawEmptyStateOverlay(QPainter &p, const QRect &r);
    void evaluateMaskLatestFrame();
    QVector<double> extractVisibleChannelSamples(int ch, const QRect &r,
                                                 double &outFirstTimeMs, double &outDtMs) const;
    void drawSerialDecodeOverlay(QPainter &p, const QRect &r);
    void drawSpiDecodeOverlay(QPainter &p, const QRect &r);
    void drawBusDecodeOverlay(QPainter &p, const QRect &r);
    void drawSerialDiffTrace(QPainter &p, const QRect &r);
    QString serialTooltipText(int frameIndex) const;
    QString spiTooltipText(int wordIndex) const;
    QString busTooltipText(int frameIndex) const;
    void drawCursors(QPainter &p, const QRect &r);
    void stampPersistence(const QRect &r);
    void invalidateTraceCache();
    void resetPixelColumnBuffer(int width) const;
    void appendPixelColumnSample(int col, int yTop, int yBot, int width,
                                 bool &hasLeft, int &leftCol, int &leftTop, int &leftBot,
                                 bool &hasRight, int &rightCol, int &rightTop, int &rightBot) const;
    void flushPixelColumns(QPainter &p, const QRect &pr,
                           bool hasLeft, int leftCol, int leftTop, int leftBot,
                           bool hasRight, int rightCol, int rightTop, int rightBot) const;

    QRect plotRect() const;
    QRect overviewRect() const;
    QRect mainPlotRect() const;
    QRect xyPlotSquare(const QRect &r) const;
    void effectiveWindowBounds(double &leftEndMs, double &spanMs, bool overview) const;
    double pixelToTimeFactor() const;
    double cursorStartTimeUs() const;
    double pixelToVoltage(int yPixel) const;
    double pixelToVoltageForChannel(int ch, int yPixel, const QRect &r) const;
    double pixelToVoltageForChannelF(int ch, double yPixel, const QRect &r) const;
    double voltageToYForChannel(int ch, double v, const QRect &r) const;
    double timeMsToX(double tMs, const QRect &r) const;
    double xToTimeMs(double xPixel, const QRect &r) const;
    double xyValueToX(int ch, double v, const QRect &sq) const;
    double xToXyValue(int ch, double xPixel, const QRect &sq) const;
    double xyValueToY(int ch, double v, const QRect &sq) const;
    double yToXyValue(int ch, double yPixel, const QRect &sq) const;
    double trigLevelToY(double volt) const;
    bool sampleValueAtTimeMs(int src, double tMs, double *outVal) const;
    bool sampleValueAtX(int ch, int xPixel, const QRect &r, double *outVal, double *outTimeUs) const;
    double boundedTimeOffset(double offsetMs) const;
    bool rollingView() const;
    void zoomTimeScale(double ms, double anchorRatio);
    double boundedTimeScale(double ms) const;
    void panTo(const QPoint &pos);
    int baselineChannelAt(const QPoint &pos) const;
    bool hasIndependentVerticalPosition(int ch) const;
    void setTraceVerticalOffset(int ch, double offset);
    void zoomToSelection(const QRect &selection);
    void updateOverviewZoomFromX(int xPixel, const QRect &ov);
    void emitViewChanged();
    const CursorGroup &activeCursorGroup() const;
    CursorGroup &activeCursorGroupMutable();
    void ensureGroupInitialized(CursorGroup &g, const QRect &r, double xOff = 0.0) const;
    void ensureAllCursorGroupsInitialized();
    void syncCursorsOnViewChange();
    void notifyCursorX(int id);
    void notifyCursorY(int id);
    void notifyActiveCursorLegacySignals(int groupIdx);
    QString channelAlias(int ch) const;
    QString sourceUnit(int src) const;
    QColor sourceColor(int src) const;
    const QVector<double> &cachedMathSeries(double *outRate = nullptr, QString *outUnit = nullptr) const;
    bool extractSourceSeriesForSnap(int src, QVector<double> &outVals, double &outBaseMs, double &outRate) const;
    CursorGroupReadout buildGroupReadout(int idx) const;
    void drawOffscreenPill(QPainter &p, const QRect &pr, int groupIdx, int cursorId,
                           const QString &text, Qt::Edge edge, double coord, const QColor &col) const;
    void drawCursorReadoutCard(QPainter &p, const QRect &pr, const QVector<CursorGroupReadout> &readouts) const;
    bool showsXCursor() const { return activeCursorGroup().showsX(); }
    bool showsYCursor() const { return activeCursorGroup().showsY(); }

    WaveformModel *m_model;
    double m_timeScaleMs = 0.05;
    double m_voltPerDiv  = 1.0;
    double m_timeOffsetMs = 0.0;
    double m_verticalOffsetV = 0.0;
    double m_trigLevelV  = 0.0;
    bool   m_active      = false;
    int m_screenNumber = 1;
    quint32 m_channelMask = 0x00000001u;

    bool m_perChannelVertical = true;
    bool m_cursorOverlayEnabled = true;
    ChannelLabelMode m_channelLabelMode = ChannelLabelBoth;
    mutable QRect m_labelModeRect;
    bool m_hoverLabelMode = false;
    bool m_hoverHBadge = false;
    bool m_hoverVBadge = false;
    QRect m_badgeOverflowRect;
    QString m_badgeOverflowText;
    int m_focusChannel = 0;

    bool m_zoomEnabled = false;
    double m_zoomFactor = 5.0;
    double m_zoomCenterRatio = 0.5;
    bool m_draggingZoomOverview = false;

    TraceRenderMode m_traceRenderMode = TraceRenderMode::Linear;
    int m_persistenceMs = 0;
    QImage m_persistenceImage;
    QSize m_persistenceLogicalSize;
    qreal m_persistenceDpr = 1.0;
    QElapsedTimer m_persistenceFadeTimer;
    quint64 m_lastPersistedSeq = 0;

    bool m_xyEnabled = false;
    int m_xyChX = 0;
    int m_xyChY = 1;
    int m_trackChannel = 0;
    bool m_rollActive = false;

    // 多组光标与交互状态
    struct CursorHitTarget {
        enum Kind { None = 0, Intersect, HandleX, HandleY, LineX, LineY, OffscreenEdge };
        Kind kind = None;
        int groupIdx = 0;
        int cursorId = 1;
        QRect rect;
    };
    struct MathSeriesCache {
        quint64 dataVersion = 0;
        bool enabled = false;
        int op = 0;
        int srcA = 0;
        int srcB = 0;
        double lowPassHz = 0.0;
        int acqMode = 0;
        int avgCount = 16;
        double sampleRate = 0.0;
        QString unit = QStringLiteral("V");
        QVector<double> values;
    };

    CursorWorkspaceState m_cursorState;
    int m_activeCursorDragGroup = -1;
    int m_draggingXCursor = 0;
    int m_draggingYCursor = 0;
    int m_selectedCursorId = 1;
    CursorRef m_lastTouchedCursor;
    bool m_draggingCursorCard = false;
    QPoint m_cardDragStartPos;
    QPointF m_cardDragStartTopLeft;
    QPoint m_cursorDragStartPos;
    double m_dragStartXA = 0.0, m_dragStartXB = 0.0;
    double m_dragStartYA = 0.0, m_dragStartYB = 0.0;
    bool m_suppressSync = false;
    mutable QRect m_cursorCardRect;
    mutable QRect m_cursorCardHeaderRect;
    mutable QVector<CursorHitTarget> m_cursorHits;
    mutable MathSeriesCache m_mathSeriesCache;

    // 拖动状态
    bool m_draggingTrigLevel = false;
    bool m_triggerLevelEditable = true;
    int m_trigDragStartY = 0;
    double m_trigDragStartV = 0.0;

    bool m_draggingT0 = false;
    int m_t0DragStartX = 0;
    double m_t0DragStartOffsetMs = 0.0;
    double m_t0DragStartHPosMs = 0.0;

    int m_draggingBaselineCh = -1;
    int m_baselineDragStartY = 0;
    double m_baselineDragStartOff = 0.0;

    bool m_draggingPan = false;
    bool m_selectingZoom = false;
    QPoint m_panStartPos;
    QPoint m_zoomStartPos;
    QPoint m_zoomCurrentPos;
    double m_panStartTimeOffsetMs = 0.0;
    double m_panStartVerticalOffsetV = 0.0;
    double m_panStartZoomCenterRatio = 0.5;
    double m_panStartZoomCenterMs = 0.0;
    double m_desiredHPosMs = 0.0;
    double m_lastEmittedHPosMs = 0.0;
    double m_trigRefRatio = 0.5;
    double m_zoomStartTimeOffsetMs = 0.0;
    double m_zoomStartVerticalOffsetV = 0.0;
    double m_zoomStartTimeScaleMs = 0.0;
    double m_zoomStartVoltPerDiv = 0.0;

    struct SerialHitRect {
        int frameIndex = -1;
        QRect rect;
    };
    struct SpiHitRect {
        int wordIndex = -1;
        QRect rect;
    };
    struct BusHitRect {
        int frameIndex = -1;
        QRect rect;
    };

    mutable QRect m_t0HitRect;
    mutable QRect m_hBadgeRect;
    mutable QRect m_vBadgeRect;
    mutable QRect m_tBadgeRect;
    mutable QRect m_addChannelHitRect;
    mutable QRect m_demoStartHitRect;
    mutable QRect m_maskBadgeHitRect;
    mutable QVector<BaselineHit> m_baselineHits;
    mutable QVector<BaselineHit> m_badgeHits;
    mutable QVector<SerialHitRect> m_serialHits;
    mutable QVector<SpiHitRect> m_spiHits;
    mutable QVector<BusHitRect> m_busHits;

    ProtocolBusKind m_activeDecodeBus = ProtocolBusKind::Serial;
    SerialDecoderConfig m_serialCfg;
    SerialDecodeResult m_serialResult;
    int m_selectedSerialFrame = -1;
    SpiDecoderConfig m_spiCfg;
    SpiDecodeResult m_spiResult;
    int m_selectedSpiWord = -1;
    bool m_busOverlayEnabled = false;
    bool m_busShowRibbon = true;
    bool m_busShowThresh = false;
    int m_busChA = 0;
    int m_busChB = -1;
    double m_busThreshHiV = 1.65;
    double m_busThreshLoV = 1.65;
    BusDecodeResult m_busResult;
    int m_selectedBusFrame = -1;

    QVector<qint16> m_drawSamples;
    std::shared_ptr<const SmbReplayRecording> m_replayRecord;
    bool m_recordReplay = false;
    SmbReplayWindow m_recordWindow;
    SmbReplayWindow m_recordZoomWindow;
    quint64 m_recordZoomFirst = 0;
    quint64 m_recordZoomEnd = 0;
    quint64 m_recordPoints = 0;
    bool m_absoluteTimeMode = false;
    qint64 recordUtcAtMs(double timeMs) const;
    quint32 m_recordSampleRate = 0;
    double m_recordDurationMs = 0.0;
    double m_recordTriggerMs = 0.0;
    bool m_recordHasTrigger = false;
    bool m_showTriggerMarkers = true;
    bool m_showTriggerLevel = true;
    bool m_recordHasTriggerLevel = false;

    mutable QVector<int> m_colMinY;
    mutable QVector<int> m_colMaxY;
    mutable QVector<quint8> m_colHas;
    mutable QVector<QLine> m_colLines;
    bool m_phosphorGrading = true;
    bool m_demoBannerActive = false;

    // Mask Pass/Fail state
    bool m_maskEnabled = false;
    bool m_maskStopOnFail = false;
    int m_maskSourceCh = 0;
    double m_maskTolXDiv = 0.15;
    double m_maskTolYDiv = 0.35;
    QVector<double> m_maskUpperV;
    QVector<double> m_maskLowerV;
    quint64 m_maskTestedFrames = 0;
    quint64 m_maskFailedFrames = 0;
    quint64 m_maskFailedPoints = 0;
    quint64 m_maskLastEvalSeq = 0;
    QVector<QPointF> m_maskViolationNormPts; // (xRatio 0..1, physicalV)

    // On-Trace Measurement Callout state
    bool m_calloutEnabled = false;
    int m_calloutCh = 0;
    MeasureMetric m_calloutMetric = MeasureMetric::Vpp;

    QPixmap m_traceCache;
    QSize m_traceCacheSize;
    qreal m_traceCacheDpr = 1.0;
    bool m_traceCacheValid = false;

    QImage m_gridImage;
    QSize m_gridImageSize;
    QImage m_traceImage;
    mutable uchar *m_directRasterBits = nullptr;
    mutable int m_directRasterBpl = 0;
    mutable int m_directRasterW = 0;
    mutable int m_directRasterH = 0;
    mutable QPoint m_directRasterOrigin;

    struct XyCacheKey {
        bool valid = false;
        quint64 dataVersion = 0;
        quint64 recordWindowSeq = 0;
        int chX = -1;
        int chY = -1;
        double scaleX = 0.0;
        double scaleY = 0.0;
        double offX = 0.0;
        double offY = 0.0;
        QRgb colorY = 0;
        QSize sqSize;
        qreal dpr = 1.0;
        bool recordReplay = false;
        double timeScaleMs = 0.0;
        double timeOffsetMs = 0.0;
    };
    QPixmap m_xyCache;
    XyCacheKey m_xyCacheKey;
    quint64 m_recordWindowSeq = 0;

    mutable QVector<SpscRingI16::PointSpan> m_spanScratch;
    mutable QVector<qint16> m_sampleScratch;
    mutable QVector<QPoint> m_xyPointsScratch;

    struct T0SampleCacheEntry {
        quint64 dataVersion = 0;
        quint64 ringWritten = 0;
        quint32 ringAvail = 0;
        double captureEndMs = 0.0;
        int coupling = 0;
        bool hwAc = false;
        int bwLimitHz = 0;
        double offsetV = 0.0;
        double probe = 1.0;
        bool inverted = false;
        int acqMode = 0;
        bool valid = false;
        bool hasValue = false;
        double value = 0.0;
    };
    mutable QHash<int, T0SampleCacheEntry> m_t0Cache;

    QPixmap m_overviewCache;
    QSize m_overviewCacheSize;
    qreal m_overviewCacheDpr = 1.0;
    bool m_overviewCacheValid = false;

    struct OfflineCondCacheEntry {
        const qint16 *dataPtr = nullptr;
        quint64 dataVersion = 0;
        int size = 0;
        qint16 firstSample = 0;
        qint16 lastSample = 0;
        int acqMode = 0;
        int coupling = 0;
        double rangeVpp = 0.0;
        double probe = 1.0;
        double offsetV = 0.0;
        int bwLimitHz = 0;
        double sampleRate = 0.0;
        quint8 cardRange = 0;
        bool inverted = false;
        bool hwAcCoupled = false;
        bool isFullPhys = false;
        bool hasMeanCode = false;
        double meanCode = 0.0;
        QVector<double> phys;
        QVector<CapturePreviewPeak> peaksL1;
        QVector<CapturePreviewPeak> peaksL2;
    };
    const OfflineCondCacheEntry &ensureOfflineCondCache(int ch, const ChannelData &info) const;
    void drawPeaksTrace(QPainter &p, const QRect &pr,
                        const QVector<CapturePreviewPeak> &peaks, int blockSize,
                        int begin, int end, double left, double span,
                        double adcScale, double offsetV, bool grounded, bool softAc, double meanCode,
                        double vdiv, double voff, const QColor &color) const;
    static void conditionLocalSlice(const qint16 *raw, int totalSize, int visBegin, int visEnd,
                                    const ChannelConditionParams &cparams, AcqProcessMode acqMode,
                                    bool hasGlobalMean, double globalMeanCode,
                                    QVector<double> &outPhys, int &outOffset);
    mutable QHash<int, OfflineCondCacheEntry> m_offlineCondCache;
};

#endif // WAVEFORMWIDGET_H
