#include "fft_panel.h"
#include "scope_thread_pools.h"
#include "voltageconverter.h"
#include "waveformmodel.h"

#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPolygonF>
#include <QWheelEvent>
#include <QtConcurrentRun>
#include <cmath>

namespace {
const QMargins kFftMargins(54, 24, 16, 22);
}

FftPanel::FftPanel(WaveformModel *model, QWidget *parent)
    : QWidget(parent), m_model(model)
{
    setMouseTracking(true);
    setToolTip(QStringLiteral("在频谱内滚轮缩放频率轴，双击恢复全频段"));
    setMinimumHeight(96);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    connect(&m_fftWatcher, &QFutureWatcher<FftAsyncOutput>::finished, this, &FftPanel::onFftFinished);
    hide();
}

FftPanel::~FftPanel()
{
    ++m_fftGeneration;
    m_fftPending = false;
    if (m_fftWatcher.isRunning())
        m_fftWatcher.waitForFinished();
}

void FftPanel::setConfig(const FftConfig &cfg)
{
    const bool recompute = !m_config.enabled || m_config.sourceCh != cfg.sourceCh ||
        m_config.window != cfg.window || m_config.unitDbv != cfg.unitDbv ||
        m_config.samplePoints != cfg.samplePoints;
    m_config = cfg;
    m_spectrumCacheValid = false;
    if (m_autoHideWhenDisabled)
        setVisible(cfg.enabled);
    if (cfg.enabled && recompute) {
        m_lastFftDataVersion = ~quint64(0);
        refreshSpectrum();
        return;
    }
    if (!cfg.enabled) {
        m_result = {};
        m_lastFftDataVersion = ~quint64(0);
    }
    update();
}

void FftPanel::setAutoHideWhenDisabled(bool on)
{
    m_autoHideWhenDisabled = on;
    if (!on) show();
    else setVisible(m_config.enabled);
}

void FftPanel::setSampleProvider(SampleProvider provider)
{
    m_sampleProvider = std::move(provider);
    m_lastFftDataVersion = ~quint64(0);
    m_spectrumCacheValid = false;
    if (m_config.enabled) refreshSpectrum();
}

void FftPanel::setPowerQualityEnabled(bool enabled)
{
    if (m_powerQualityEnabled == enabled) return;
    m_powerQualityEnabled = enabled;
    m_lastFftDataVersion = ~quint64(0);
    if (enabled) refreshSpectrum();
}

void FftPanel::refreshSpectrum()
{
    if (!m_model || !m_config.enabled) {
        ++m_fftGeneration;
        m_fftPending = false;
        m_emptyHint.clear();
        m_result = {};
        m_spectrumCacheValid = false;
        m_lastFftDataVersion = ~quint64(0);
        if (m_powerQualityEnabled) emit powerQualityUpdated({}, {}, {}, 0.0);
        update();
        return;
    }
    const int ch = qBound(0, m_config.sourceCh, m_model->numChannels() - 1);
    const AcqProcessMode procMode = m_model->acqProcessMode();
    if (!m_sampleProvider) {
        const quint64 dver = m_model->dataVersion();
        const auto &cdCheck = m_model->channel(ch);
        if (dver == m_lastFftDataVersion &&
            m_lastFftSourceCh == ch &&
            m_lastFftWindow == int(m_config.window) &&
            m_lastFftUnitDbv == m_config.unitDbv &&
            m_lastFftPoints == m_config.samplePoints &&
            m_lastFftPowerQ == m_powerQualityEnabled &&
            m_lastFftProcMode == int(procMode) &&
            m_traceColor == cdCheck.color &&
            m_sourceLabel == cdCheck.displayName(ch)) {
            return;
        }
    }
    if (m_fftInFlight) {
        m_fftPending = true;
        return;
    }

    const auto &cd = m_model->channel(ch);
    m_traceColor = cd.color;
    m_sourceLabel = cd.displayName(ch);
    const QString sourceLabel = m_sourceLabel;
    const QString unit = cd.unit;
    const FftConfig cfg = m_config;
    const bool needPower = m_powerQualityEnabled;
    const int points = cfg.samplePoints > 0 ? cfg.samplePoints : int(FftConfig::AutoSampleLimit);
    if (!m_sampleProvider) {
        m_lastFftDataVersion = m_model->dataVersion();
        m_lastFftSourceCh = ch;
        m_lastFftWindow = int(cfg.window);
        m_lastFftUnitDbv = cfg.unitDbv;
        m_lastFftPoints = cfg.samplePoints;
        m_lastFftPowerQ = needPower;
        m_lastFftProcMode = int(procMode);
    }

    double rate = 0.0;
    QString preHint;
    QVector<double> prePhys;
    QVector<qint16> rawSnap;
    int rawOffset = 0;
    int rawCount = 0;
    ChannelConditionParams cparams;
    bool useRaw = false;

    if (m_sampleProvider) {
        prePhys = m_sampleProvider(ch, points, &rate, &preHint);
    } else {
        const auto &completed = m_model->completedCapture();
        if (completed.received && (completed.mask & (1u << ch))) {
            rate = completed.sampleRate;
            if (!cd.processedSamples.isEmpty()) {
                const int n = cd.processedSamples.size();
                prePhys = (points > 0 && n > points) ? cd.processedSamples.mid(n - points) : cd.processedSamples;
            } else if (!cd.samples.isEmpty()) {
                const int avail = qMin(completed.points, cd.samples.size());
                const int take = (points > 0 && avail > points) ? points : avail;
                rawSnap = cd.samples; // O(1) 隐式共享，零拷贝
                rawOffset = avail - take;
                rawCount = take;
                cparams = cd.conditionParams((completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
                cparams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
                cparams.cardRange = completed.cardRange;
                useRaw = true;
            }
        } else {
            rate = cd.sampleRate;
            if (!cd.offlineData && cd.ring && cd.ring->available() > 0) {
                quint32 count = qMin(cd.ring->available(), quint32(qBound(64, points, 1048576)));
                if (cd.ring->indexed()) {
                    const quint64 end = cd.ring->endPoint();
                    const auto spans = cd.ring->pointSpans(end > count ? end - count : 0, end);
                    if (!spans.isEmpty()) count = quint32(spans.last().end - spans.last().first);
                }
                rawSnap.resize(int(count));
                rawSnap.resize(int(cd.ring->readWindowBack(rawSnap.data(), count)));
                rawOffset = 0;
                rawCount = rawSnap.size();
                cparams = cd.conditionParams(cd.hwAcCoupled);
                useRaw = true;
            } else if (!cd.samples.isEmpty()) {
                const int take = (points > 0 && cd.samples.size() > points) ? points : cd.samples.size();
                rawSnap = cd.samples; // O(1) 隐式共享，零拷贝
                rawOffset = cd.samples.size() - take;
                rawCount = take;
                cparams = cd.conditionParams(cd.hwAcCoupled);
                useRaw = true;
            }
        }
    }
    if (rate <= 0.0) rate = cd.sampleRate;

    const quint64 gen = ++m_fftGeneration;
    m_fftInFlight = true;
    m_fftPending = false;
    const QLocale loc = locale();

    m_fftWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::computePool(),
        [gen, cfg, points, rate, preHint, prePhys, rawSnap, rawOffset, rawCount,
         cparams, procMode, useRaw, needPower, sourceLabel, unit, loc]() -> FftAsyncOutput {
            FftAsyncOutput out;
            out.generation = gen;
            out.emptyHint = preHint;
            out.sourceLabel = sourceLabel;
            out.unit = unit;
            out.rate = rate;

            QVector<double> vals = prePhys;
            if (useRaw && rawCount > 0 && rawOffset >= 0 && rawOffset + rawCount <= rawSnap.size()) {
                vals = ScopeDsp::conditionSamples(rawSnap.constData() + rawOffset, rawCount, cparams);
                if (procMode == AcqProcessMode::HiRes) {
                    const int boxW = qBound(4, vals.size() / 400, 16);
                    vals = ScopeDsp::applyHiRes(vals, boxW);
                }
            }

            out.result = ScopeDsp::computeFft(vals, rate, cfg.window, cfg.unitDbv, cfg.samplePoints);
            if (out.emptyHint.isEmpty() && cfg.samplePoints > 0 && vals.size() < points) {
                out.emptyHint = QStringLiteral("连续样点不足：%1 / %2 点")
                                    .arg(loc.toString(vals.size()), loc.toString(points));
            }
            if (needPower) {
                const int used = out.result.valid ? out.result.inputPoints : vals.size();
                out.powerMetrics = ScopeDsp::measureChannel(
                    used == vals.size() ? vals : vals.mid(vals.size() - used), rate);
                out.hasPowerQuality = true;
            }
            return out;
        }));
}

void FftPanel::onFftFinished()
{
    m_fftInFlight = false;
    const FftAsyncOutput out = m_fftWatcher.result();
    if (out.generation == m_fftGeneration && m_config.enabled) {
        m_emptyHint = out.emptyHint;
        m_result = out.result;
        m_spectrumCacheValid = false;
        if (m_powerQualityEnabled && out.hasPowerQuality)
            emit powerQualityUpdated(out.powerMetrics, out.sourceLabel, out.unit, out.rate);
        update();
    }
    if (m_fftPending) {
        m_fftPending = false;
        refreshSpectrum();
    }
}

QRect FftPanel::spectrumRect() const
{
    return rect().marginsRemoved(kFftMargins);
}

QPair<double, double> FftPanel::visibleFrequencyRange() const
{
    const double maxHz = m_result.nyquistHz;
    const double low = qBound(0.0, m_config.startHz, maxHz);
    const double high = m_config.stopHz > 0.0 ? qMin(m_config.stopHz, maxHz) : maxHz;
    return low < high ? qMakePair(low, high) : qMakePair(0.0, maxHz);
}

void FftPanel::changeFrequencyRange(double startHz, double stopHz)
{
    m_config.startHz = startHz;
    m_config.stopHz = stopHz;
    m_spectrumCacheValid = false;
    emit frequencyRangeChanged(startHz, stopHz);
    update();
}

void FftPanel::rebuildSpectrumCache(const QRect &r, qreal dpr)
{
    const QSize targetSize(qMax(1, qRound(width() * dpr)), qMax(1, qRound(height() * dpr)));
    if (m_spectrumCache.size() != targetSize)
        m_spectrumCache = QPixmap(targetSize);
    m_spectrumCache.setDevicePixelRatio(dpr);
    m_spectrumCache.fill(QColor(0x07, 0x0B, 0x12));

    QPainter p(&m_spectrumCache);
    p.setFont(font());
    p.setRenderHint(QPainter::Antialiasing, false);
    p.setPen(QColor("#2A394C"));
    p.drawRect(rect().adjusted(0, 0, -1, -1));

    const QString header = m_result.valid
        ? QStringLiteral("%1 · %2 点 · Δf %3%4")
              .arg(m_sourceLabel, locale().toString(m_result.fftSize),
                   ScopeDsp::formatSiValue(m_result.freqStepHz, QStringLiteral("Hz"), 3))
              .arg(m_result.inputPoints == m_result.fftSize ? QString()
                  : QStringLiteral(" · 实际 %1 点").arg(m_result.inputPoints))
        : (m_emptyHint.isEmpty()
            ? QStringLiteral("FFT 频谱 · %1 · 无有效采样数据").arg(m_sourceLabel)
            : QStringLiteral("FFT 频谱 · %1 · %2").arg(m_sourceLabel, m_emptyHint));
    p.setPen(QColor("#79DBFF"));
    p.drawText(QRect(10, 2, width() - 20, 18), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(header, Qt::ElideRight, width() - 20));

    if (r.width() <= 20 || r.height() <= 20) {
        m_spectrumCacheSize = size();
        m_spectrumCacheDpr = dpr;
        m_spectrumCacheValid = true;
        return;
    }

    // 网格（无 AA cosmetic 1px）
    p.setPen(QPen(QColor(0x1E, 0x2C, 0x40), 0));
    for (int i = 0; i <= 10; ++i) {
        const int x = r.left() + i * r.width() / 10;
        p.drawLine(x, r.top(), x, r.bottom());
    }
    for (int i = 0; i <= 6; ++i) {
        const int y = r.top() + i * r.height() / 6;
        p.drawLine(r.left(), y, r.right(), y);
    }

    if (!m_config.enabled) {
        p.setPen(QColor("#75869B"));
        p.drawText(r, Qt::AlignCenter | Qt::TextWordWrap,
                   QStringLiteral("打开「FFT 频谱」面板后计算频谱"));
        m_spectrumCacheSize = size();
        m_spectrumCacheDpr = dpr;
        m_spectrumCacheValid = true;
        return;
    }

    if (!m_result.valid || m_result.magnitudes.size() < 2) {
        m_spectrumCacheSize = size();
        m_spectrumCacheDpr = dpr;
        m_spectrumCacheValid = true;
        return;
    }

    const auto range = visibleFrequencyRange();
    const double lowHz = range.first;
    const double highHz = range.second;
    const double widthHz = highHz - lowHz;
    if (widthHz <= 0.0) {
        m_spectrumCacheSize = size();
        m_spectrumCacheDpr = dpr;
        m_spectrumCacheValid = true;
        return;
    }
    const double invWidthHz = (r.width() - 1) / widthHz;
    auto xForFrequency = [&](double hz) {
        return r.left() + (hz - lowHz) * invWidthHz;
    };
    const double ySpan = qMax(1e-6, m_result.yMax - m_result.yMin);
    const double invYSpan = r.height() / ySpan;
    QFont f = p.font();
    f.setPointSize(8);
    p.setFont(f);
    p.setPen(QColor("#9FB0C7"));
    for (int i = 0; i <= 6; i += 2) {
        const int y = r.top() + i * r.height() / 6;
        const double v = m_result.yMax - ySpan * double(i) / 6.0;
        p.drawText(QRect(2, y - 8, r.left() - 6, 16), Qt::AlignRight | Qt::AlignVCenter,
                   QString::number(v, 'f', m_result.unitDbv ? 0 : 2));
    }
    const double df = m_result.freqStepHz;
    const int digits = qBound(3, 1 + int(std::ceil(std::log10(highHz / qMin(df, widthHz / 10.0)))), 8);
    QString labels[6];
    int widest = 0;
    const QFontMetrics fm = p.fontMetrics();
    for (int i = 0; i <= 5; ++i) {
        labels[i] = ScopeDsp::formatSiValue(lowHz + widthHz * i / 5.0, QStringLiteral("Hz"), digits);
        widest = qMax(widest, fm.horizontalAdvance(labels[i]));
    }
    const int labelStep = r.width() >= 5 * (widest + 10) ? 1 : 5;
    for (int i = 0; i <= 5; i += labelStep) {
        const int x = qRound(xForFrequency(lowHz + widthHz * i / 5.0));
        const QString &lbl = labels[i];
        const int w = fm.horizontalAdvance(lbl) + 6;
        p.drawText(QRect(qBound(2, x - w / 2, qMax(2, width() - w - 2)), r.bottom() + 3, w, 16),
                   Qt::AlignCenter, lbl);
    }

    // 频谱曲线与填充（预分配，零 prepend，无 QStroker）
    p.save();
    p.setClipRect(r);
    const int bins = m_result.magnitudes.size();
    const double *magPtr = m_result.magnitudes.constData();
    const int firstBin = qBound(0, int(std::floor(lowHz / df)), bins - 1);
    const int lastBin = qBound(firstBin, int(std::ceil(highHz / df)), bins - 1);
    const int step = qMax(1, (lastBin - firstBin + 1) / (r.width() * 2));
    const int estPts = (lastBin - firstBin) / step + 2;
    QPolygonF curve;
    QPolygonF fillPoly;
    curve.reserve(estPts);
    fillPoly.reserve(estPts + 2);
    fillPoly.append(QPointF(0.0, r.bottom())); // 占位，循环后填入首点 x
    for (int first = firstBin; first <= lastBin; first += step) {
        int bestIdx = first;
        double bestMag = magPtr[first];
        const int blkEnd = qMin(first + step, lastBin + 1);
        for (int k = first + 1; k < blkEnd; ++k) {
            if (magPtr[k] > bestMag) {
                bestMag = magPtr[k];
                bestIdx = k;
            }
        }
        const double x = xForFrequency(bestIdx * df);
        const double clamped = qBound(0.0, (bestMag - m_result.yMin) * invYSpan, double(r.height()));
        const double y = r.bottom() - clamped;
        const QPointF pt(x, y);
        curve.append(pt);
        fillPoly.append(pt);
    }
    if (!curve.isEmpty()) {
        fillPoly[0] = QPointF(curve.first().x(), r.bottom());
        fillPoly.append(QPointF(curve.last().x(), r.bottom()));

        QColor fillCol = m_traceColor;
        fillCol.setAlpha(45);
        p.setPen(Qt::NoPen);
        p.setBrush(fillCol);
        p.drawPolygon(fillPoly);

        QPen tracePen(m_traceColor, 0);
        tracePen.setCosmetic(true);
        p.setPen(tracePen);
        p.setBrush(Qt::NoBrush);
        p.drawPolyline(curve);
    }

    // 主峰标注
    p.setRenderHint(QPainter::Antialiasing, true);
    for (int i = 0; i < m_result.peaks.size(); ++i) {
        const auto &pk = m_result.peaks.at(i);
        if (pk.freqHz < lowHz || pk.freqHz > highHz) continue;
        const double px = xForFrequency(pk.freqHz);
        const double py = r.bottom() - qBound(0.0, (pk.magnitude - m_result.yMin) * invYSpan, double(r.height()));
        p.setPen(QColor("#FFE480"));
        p.setBrush(QColor("#FF9F43"));
        p.drawEllipse(QPointF(px, py), 3.0, 3.0);
        const QString tag = QStringLiteral("%1 (%2 %3)")
            .arg(ScopeDsp::formatSiValue(pk.freqHz, QStringLiteral("Hz"), 4))
            .arg(pk.magnitude, 0, 'f', m_result.unitDbv ? 1 : 3)
            .arg(m_result.unitLabel);
        const int tw = fm.horizontalAdvance(tag) + 6;
        const int tx = qBound(r.left() + 2, qRound(px) + 5, qMax(r.left() + 2, r.right() - tw - 2));
        const int ty = qMax(r.top() + 12, qRound(py) - 6 + (i % 2) * 14);
        p.drawText(QPoint(tx, ty), tag);
    }
    p.restore();

    m_spectrumCacheSize = size();
    m_spectrumCacheDpr = dpr;
    m_spectrumCacheValid = true;
}

void FftPanel::paintEvent(QPaintEvent *)
{
    const QRect r = spectrumRect();
    const qreal dpr = devicePixelRatioF();
    if (!m_spectrumCacheValid || m_spectrumCacheSize != size() ||
        !qFuzzyCompare(1.0 + m_spectrumCacheDpr, 1.0 + dpr) || m_spectrumCache.isNull()) {
        rebuildSpectrumCache(r, dpr);
    }

    QPainter p(this);
    p.drawPixmap(0, 0, m_spectrumCache);

    // 悬停读数（仅绘制十字线与读数，底层频谱零重绘）
    if (m_config.enabled && m_result.valid && m_result.magnitudes.size() >= 2 &&
        r.width() > 20 && r.height() > 20 && r.contains(m_hoverPos)) {
        const auto range = visibleFrequencyRange();
        const double lowHz = range.first;
        const double highHz = range.second;
        const double widthHz = highHz - lowHz;
        if (widthHz > 0.0) {
            const double df = m_result.freqStepHz;
            const int bins = m_result.magnitudes.size();
            const int firstBin = qBound(0, int(std::floor(lowHz / df)), bins - 1);
            const int lastBin = qBound(firstBin, int(std::ceil(highHz / df)), bins - 1);
            const double ySpan = qMax(1e-6, m_result.yMax - m_result.yMin);
            const double ratio = double(m_hoverPos.x() - r.left()) / (r.width() - 1);
            const int k = qBound(firstBin, qRound((lowHz + ratio * widthHz) / df), lastBin);
            const double fHz = m_result.frequenciesHz.at(k);
            const double mag = m_result.magnitudes.at(k);
            const double x = r.left() + (fHz - lowHz) / widthHz * (r.width() - 1);
            const double y = r.bottom() - qBound(0.0, (mag - m_result.yMin) / ySpan, 1.0) * r.height();

            p.setClipRect(r);
            QFont f = p.font();
            f.setPointSize(8);
            p.setFont(f);
            p.setPen(QPen(QColor("#64C9EF"), 1, Qt::DashLine));
            p.drawLine(m_hoverPos.x(), r.top(), m_hoverPos.x(), r.bottom());
            p.setRenderHint(QPainter::Antialiasing, true);
            p.drawEllipse(QPointF(x, y), 3.5, 3.5);
            p.setPen(QColor("#E5F8FF"));
            p.drawText(QRect(r.right() - 210, r.top() + 2, 206, 16), Qt::AlignRight | Qt::AlignVCenter,
                       QStringLiteral("%1 · %2 %3").arg(ScopeDsp::formatSiValue(fHz, QStringLiteral("Hz"), 4))
                           .arg(mag, 0, 'f', 2).arg(m_result.unitLabel));
        }
    }
}

void FftPanel::mouseMoveEvent(QMouseEvent *event)
{
    m_hoverPos = event->pos();
    if (isVisible()) update();
    QWidget::mouseMoveEvent(event);
}

void FftPanel::leaveEvent(QEvent *event)
{
    m_hoverPos = QPoint(-1, -1);
    if (isVisible()) update();
    QWidget::leaveEvent(event);
}

void FftPanel::wheelEvent(QWheelEvent *event)
{
    const QRect plot = spectrumRect();
    const QPoint pos = event->position().toPoint();
    const int delta = event->angleDelta().y();
    if (!m_result.valid || plot.width() < 2 || !plot.contains(pos) || delta == 0) {
        QWidget::wheelEvent(event);
        return;
    }
    const auto range = visibleFrequencyRange();
    const double widthHz = range.second - range.first;
    const double fraction = double(pos.x() - plot.left()) / (plot.width() - 1);
    const double anchorHz = range.first + widthHz * fraction;
    const double newWidth = qBound(qMin(widthHz, 2.0 * m_result.freqStepHz),
                                   widthHz * std::pow(0.8, delta / 120.0),
                                   m_result.nyquistHz);
    if (newWidth >= m_result.nyquistHz) {
        changeFrequencyRange(0.0, 0.0);
    } else {
        const double start = qBound(0.0, anchorHz - newWidth * fraction, m_result.nyquistHz - newWidth);
        changeFrequencyRange(start, start + newWidth);
    }
    event->accept();
}

void FftPanel::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && spectrumRect().contains(event->pos())) {
        changeFrequencyRange(0.0, 0.0);
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}
