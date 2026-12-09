#include "round_density_strip.h"
#include "frame_def.h"

#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPolygonF>
#include <QResizeEvent>
#include <QToolTip>
#include <algorithm>
#include <cmath>

RoundDensityStrip::RoundDensityStrip(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("roundDensityStrip"));
    setFixedHeight(26);
    setMouseTracking(true);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void RoundDensityStrip::setRounds(const SmbRecordInfo &info,
                                  const std::shared_ptr<const QVector<SmbRoundMeta>> &rounds,
                                  quint64 version,
                                  quint32 currentRound)
{
    const bool sameData = (m_rounds == rounds && m_roundsVersion == version &&
                           m_info.directory == info.directory);
    m_info = info;
    m_rounds = rounds;
    m_roundsVersion = version;
    m_currentRound = currentRound;
    if (!sameData)
        rebuildBuckets();
    update();
}

void RoundDensityStrip::setCurrentRound(quint32 round)
{
    if (m_currentRound == round) return;
    m_currentRound = round;
    update();
}

void RoundDensityStrip::setAxisMode(AxisMode mode)
{
    if (m_axisMode == mode) return;
    m_axisMode = mode;
    rebuildBuckets();
    update();
}

void RoundDensityStrip::clear()
{
    m_rounds.reset();
    m_roundsVersion = 0;
    m_currentRound = 0;
    m_buckets.clear();
    m_hasTimeRange = false;
    update();
}

bool RoundDensityStrip::effectiveByTime() const
{
    return m_axisMode == ByTime && m_hasTimeRange;
}

void RoundDensityStrip::rebuildBuckets()
{
    m_buckets.clear();
    m_hasTimeRange = false;
    m_firstEpochNs = -1;
    m_lastEpochNs = -1;
    m_maxBucketCount = 1;

    if (!m_rounds || m_rounds->isEmpty()) return;

    // 检查是否具备有效单调时间范围
    qint64 minEp = -1, maxEp = -1;
    for (const auto &m : *m_rounds) {
        if (m.triggerEpochNs < 0) continue;
        if (minEp < 0 || m.triggerEpochNs < minEp) minEp = m.triggerEpochNs;
        if (maxEp < 0 || m.triggerEpochNs > maxEp) maxEp = m.triggerEpochNs;
    }
    if (minEp >= 0 && maxEp > minEp) {
        m_firstEpochNs = minEp;
        m_lastEpochNs = maxEp;
        m_hasTimeRange = true;
    }

    const int w = qMax(16, width() - 12);
    m_bucketWidth = w;
    m_buckets.resize(w);
    const int n = m_rounds->size();
    const bool byTime = effectiveByTime();
    const double spanNs = byTime ? double(m_lastEpochNs - m_firstEpochNs) : 1.0;

    for (int i = 0; i < n; ++i) {
        const auto &m = m_rounds->at(i);
        double frac = 0.0;
        if (byTime && m.triggerEpochNs >= m_firstEpochNs) {
            frac = double(m.triggerEpochNs - m_firstEpochNs) / spanNs;
        } else {
            frac = (n > 1) ? double(i) / double(n - 1) : 0.5;
        }
        const int b = qBound(0, int(std::floor(frac * double(w - 1) + 0.5)), w - 1);
        auto &bk = m_buckets[b];
        if (bk.firstIdx < 0) bk.firstIdx = i;
        ++bk.count;
        if (m.triggerEvent == FRAME_TRIGGER_EVENT_EDGE) ++bk.edgeCount;
        else if (m.triggerEvent == FRAME_TRIGGER_EVENT_AUTO) ++bk.autoCount;
        else if (m.triggerEvent == FRAME_TRIGGER_EVENT_FORCED ||
                 m.triggerEvent == FRAME_TRIGGER_EVENT_SOFTWARE) ++bk.forcedCount;
        if (bk.count > m_maxBucketCount) m_maxBucketCount = bk.count;
    }
}

double RoundDensityStrip::xForRoundIndex(int idx) const
{
    if (!m_rounds || m_rounds->isEmpty() || idx < 0 || idx >= m_rounds->size()) return 6.0;
    const double left = 6.0;
    const double spanW = qMax(16.0, double(width() - 12));
    const int n = m_rounds->size();
    double frac = (n > 1) ? double(idx) / double(n - 1) : 0.5;
    if (effectiveByTime()) {
        const qint64 ep = m_rounds->at(idx).triggerEpochNs;
        if (ep >= m_firstEpochNs && m_lastEpochNs > m_firstEpochNs) {
            frac = qBound(0.0, double(ep - m_firstEpochNs) / double(m_lastEpochNs - m_firstEpochNs), 1.0);
        }
    }
    return left + frac * spanW;
}

int RoundDensityStrip::roundIndexForX(int x) const
{
    if (!m_rounds || m_rounds->isEmpty()) return -1;
    const double left = 6.0;
    const double spanW = qMax(16.0, double(width() - 12));
    const double frac = qBound(0.0, (double(x) - left) / spanW, 1.0);
    const int n = m_rounds->size();
    if (!effectiveByTime()) {
        return qBound(0, int(std::round(frac * double(n - 1))), n - 1);
    }
    const qint64 targetEp = m_firstEpochNs + qint64(std::llround(frac * double(m_lastEpochNs - m_firstEpochNs)));
    const auto it = std::lower_bound(m_rounds->cbegin(), m_rounds->cend(), targetEp,
        [](const SmbRoundMeta &m, qint64 target) { return m.triggerEpochNs < target; });
    if (it == m_rounds->cend()) return n - 1;
    if (it == m_rounds->cbegin()) return 0;
    const auto prev = it - 1;
    return (qAbs(it->triggerEpochNs - targetEp) < qAbs(prev->triggerEpochNs - targetEp))
        ? int(it - m_rounds->cbegin()) : int(prev - m_rounds->cbegin());
}

void RoundDensityStrip::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (m_rounds && !m_rounds->isEmpty())
        rebuildBuckets();
}

void RoundDensityStrip::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF track(6.0, 4.0, qMax(16.0, double(width() - 12)), double(height() - 8));
    p.setPen(QPen(QColor(0x1E, 0x32, 0x48), 1.0));
    p.setBrush(QColor(0x07, 0x0D, 0x16));
    p.drawRoundedRect(track, 4.0, 4.0);

    if (!m_rounds || m_rounds->isEmpty()) return;
    if (m_bucketWidth != qMax(16, width() - 12))
        rebuildBuckets();

    // 1. 绘制事件密度刻度柱
    const qreal barBottom = track.bottom() - 2.0;
    const qreal maxBarH = qMax(4.0, track.height() - 4.0);
    const double logMax = std::log1p(double(qMax(1, m_maxBucketCount)));
    p.setRenderHint(QPainter::Antialiasing, false);
    for (int b = 0; b < m_buckets.size(); ++b) {
        const auto &bk = m_buckets.at(b);
        if (bk.count <= 0) continue;
        // 混合事件配色：有边沿触发优先冰青，其次自动触发琥珀，再次强制橙，否则灰蓝
        QColor col(0x64, 0x7A, 0x94);
        if (bk.edgeCount > 0) col = QColor(0x38, 0xBD, 0xF8);
        else if (bk.autoCount > 0) col = QColor(0xF5, 0x9E, 0x0B);
        else if (bk.forcedCount > 0) col = QColor(0xFB, 0x92, 0x3C);

        const double ratio = (m_maxBucketCount <= 1) ? 0.72
            : qBound(0.28, std::log1p(double(bk.count)) / logMax, 1.0);
        const qreal barH = qMax(3.0, ratio * maxBarH);
        const int px = int(track.left()) + b;
        p.setPen(col);
        p.drawLine(px, int(std::round(barBottom - barH)), px, int(std::round(barBottom)));
    }
    p.setRenderHint(QPainter::Antialiasing, true);

    // 2. 悬停虚线
    if (m_hovering && !m_dragging) {
        const double hx = qBound(track.left(), double(m_hoverX), track.right());
        p.setPen(QPen(QColor(0x94, 0xD8, 0xF8, 175), 1.0, Qt::DashLine));
        p.drawLine(QPointF(hx, track.top() + 1.0), QPointF(hx, track.bottom() - 1.0));
    }

    // 3. 当前轮次白针游标
    if (m_currentRound > 0) {
        const auto it = std::lower_bound(m_rounds->cbegin(), m_rounds->cend(), m_currentRound,
            [](const SmbRoundMeta &m, quint32 r) { return m.round < r; });
        if (it != m_rounds->cend() && it->round == m_currentRound) {
            const int curIdx = int(it - m_rounds->cbegin());
            const double cx = qBound(track.left() + 1.0, xForRoundIndex(curIdx), track.right() - 1.0);
            p.setPen(QPen(QColor(0xF8, 0xFA, 0xFC), 2.0));
            p.drawLine(QPointF(cx, track.top()), QPointF(cx, track.bottom()));
            QPolygonF tri;
            tri << QPointF(cx, track.top() + 5.0)
                << QPointF(cx - 4.0, track.top() - 1.0)
                << QPointF(cx + 4.0, track.top() - 1.0);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0xF8, 0xFA, 0xFC));
            p.drawPolygon(tri);
        }
    }
}

void RoundDensityStrip::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_rounds && !m_rounds->isEmpty()) {
        m_dragging = true;
        const int idx = roundIndexForX(event->pos().x());
        if (idx >= 0 && idx < m_rounds->size()) {
            const quint32 r = m_rounds->at(idx).round;
            m_currentRound = r;
            update();
            emit roundSelected(r);
        }
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void RoundDensityStrip::mouseMoveEvent(QMouseEvent *event)
{
    m_hovering = true;
    m_hoverX = event->pos().x();
    if (m_rounds && !m_rounds->isEmpty()) {
        const int idx = roundIndexForX(m_hoverX);
        if (idx >= 0 && idx < m_rounds->size()) {
            const auto &m = m_rounds->at(idx);
            if (m_dragging) {
                if (m_currentRound != m.round) {
                    m_currentRound = m.round;
                    emit roundSelected(m.round);
                }
            } else {
                const QString evTxt = (m.triggerEvent == FRAME_TRIGGER_EVENT_EDGE) ? QStringLiteral("边沿")
                                    : (m.triggerEvent == FRAME_TRIGGER_EVENT_AUTO) ? QStringLiteral("自动")
                                    : (m.triggerEvent == FRAME_TRIGGER_EVENT_FORCED) ? QStringLiteral("强制")
                                    : QStringLiteral("触发");
                QString tip = QStringLiteral("第 %1 轮 · %2").arg(QLocale().toString(m.round), evTxt);
                if (m.triggerEpochNs >= 0) {
                    tip += QStringLiteral(" · %1")
                        .arg(formatDisplayEpochNsClock(m_info.toUtcEpochNs(m.triggerEpochNs), 3, false));
                }
                QToolTip::showText(event->globalPos(), tip, this);
            }
        }
    }
    update();
}

void RoundDensityStrip::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        m_dragging = false;
        update();
    }
    QWidget::mouseReleaseEvent(event);
}

void RoundDensityStrip::leaveEvent(QEvent *event)
{
    m_hovering = false;
    update();
    QWidget::leaveEvent(event);
}
