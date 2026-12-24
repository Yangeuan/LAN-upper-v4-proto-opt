#include "eye_diagram_engine.h"

#include <algorithm>
#include <cmath>

namespace {
struct Stats {
    int n = 0;
    double mean = 0, m2 = 0, min = 0, max = 0;
    void add(double v) {
        if (!n) min = max = v;
        min = std::min(min, v);
        max = std::max(max, v);
        const double delta = v - mean;
        mean += delta / ++n;
        m2 += delta * (v - mean);
    }
    double sigma() const { return n ? std::sqrt(std::max(0.0, m2 / n)) : 0; }
};

double sample(const QVector<double> &s, double t)
{
    t = qBound(0.0, t, double(s.size() - 1));
    const int i = int(t);
    return s[i] + (s[qMin(i + 1, int(s.size()) - 1)] - s[i]) * (t - i);
}

struct Edge { double t; bool rising; };

// Schmitt qualification suppresses recrossings. Timestamp the actual threshold,
// not the later hysteresis boundary, using linear interpolation.
QVector<Edge> edges(const QVector<double> &s, double threshold, double hysteresis,
                    EyeDiagramConfig::Edge select)
{
    QVector<Edge> result;
    bool high = s.first() >= threshold;
    double t = -1;
    for (int i = 1; i < s.size(); ++i) {
        if ((s[i] >= threshold) != (s[i-1] >= threshold))
            t = i - 1 + (threshold - s[i-1]) / (s[i] - s[i-1]);
        if (high ? s[i] >= threshold - hysteresis : s[i] < threshold + hysteresis) continue;
        high = !high;
        if (t >= 0 && (select == EyeDiagramConfig::Both || high == (select == EyeDiagramConfig::Rising)))
            result.append(Edge{t, high});
    }
    return result;
}

double estimateSamplesPerUi(const QVector<Edge> &transitions)
{
    if (transitions.size() < 2) return 0.0;
    QVector<double> intervals;
    intervals.reserve(transitions.size() - 1);
    for (int i = 1; i < transitions.size(); ++i) {
        const double dt = transitions[i].t - transitions[i - 1].t;
        if (std::isfinite(dt) && dt >= 2.0)
            intervals.append(dt);
    }
    if (intervals.isEmpty()) return 0.0;
    std::sort(intervals.begin(), intervals.end());
    // 20th percentile targets single-UI transitions in NRZ/PRBS/UART while rejecting rare glitches.
    const int qIdx = qBound(0, int(intervals.size() * 0.20), int(intervals.size()) - 1);
    double est = intervals.at(qIdx);
    for (int pass = 0; pass < 2; ++pass) {
        const double tol = (pass == 0) ? 0.25 : 0.18;
        const double maxK = (pass == 0) ? 8.0 : 12.0;
        double sumDt = 0.0;
        double sumK = 0.0;
        for (double dt : intervals) {
            const double k = std::round(dt / est);
            if (k >= 1.0 && k <= maxK) {
                const double cand = dt / k;
                if (std::abs(cand - est) <= tol * est) {
                    sumDt += dt;
                    sumK += k;
                }
            }
        }
        if (sumK > 0.0) est = sumDt / sumK;
    }
    return est;
}

// Exact Cyrus-Beck segment intersection test against a convex 6-vertex hex mask.
bool segmentIntersectsHexMask(const QPointF &p0, const QPointF &p1, const QVector<QPointF> &poly)
{
    if (poly.size() != 6 || !std::isfinite(p0.x()) || !std::isfinite(p0.y()) ||
        !std::isfinite(p1.x()) || !std::isfinite(p1.y()))
        return false;
    const double minX = poly[0].x(), maxX = poly[3].x();
    const double minY = poly[1].y(), maxY = poly[4].y();
    if (std::max(p0.x(), p1.x()) < minX || std::min(p0.x(), p1.x()) > maxX ||
        std::max(p0.y(), p1.y()) < minY || std::min(p0.y(), p1.y()) > maxY)
        return false;
    const QPointF d = p1 - p0;
    // Determine winding sign from the first two edges.
    const QPointF e0 = poly[1] - poly[0], e1 = poly[2] - poly[1];
    const double wind = (e0.x() * e1.y() - e0.y() * e1.x()) >= 0.0 ? 1.0 : -1.0;
    double t0 = 0.0, t1 = 1.0;
    for (int i = 0; i < 6; ++i) {
        const QPointF a = poly[i];
        const QPointF b = poly[(i + 1) % 6];
        // Inward normal for CCW polygon (scaled by wind).
        const double nx = wind * (a.y() - b.y());
        const double ny = wind * (b.x() - a.x());
        const double num = nx * (a.x() - p0.x()) + ny * (a.y() - p0.y());
        const double den = nx * d.x() + ny * d.y();
        if (std::abs(den) < 1e-18) {
            if (num > 0.0) return false;
        } else {
            const double t = num / den;
            if (den < 0.0) {
                if (t > t1) return false;
                if (t > t0) t0 = t;
            } else {
                if (t < t0) return false;
                if (t < t1) t1 = t;
            }
        }
    }
    return t0 <= t1;
}
}

namespace EyeDiagramEngine {
QVector<QPointF> computeHexMask(const EyeDiagramConfig &cfg, double lo, double hi)
{
    const double cx = cfg.uiSpan * .5;
    const double cy = std::isfinite(cfg.maskCenterV) ? cfg.maskCenterV : (lo + hi) * .5;
    const double w = cfg.maskHalfWidthUi;
    const double h = cfg.maskAutoRatio > 0 ? (hi - lo) * cfg.maskAutoRatio : cfg.maskHalfHeightV;
    if (!(w > 0 && h > 0)) return {};
    return {{cx-w, cy}, {cx-w*.5, cy-h}, {cx+w*.5, cy-h},
            {cx+w, cy}, {cx+w*.5, cy+h}, {cx-w*.5, cy+h}};
}

bool pointInHexMask(const QPointF &p, const QVector<QPointF> &poly)
{
    if (poly.size() != 6 || !std::isfinite(p.x()) || !std::isfinite(p.y())) return false;
    bool pos = false, neg = false;
    for (int i = 0; i < 6; ++i) {
        const auto a = poly[(i+1)%6] - poly[i], b = p - poly[i];
        const double cross = a.x()*b.y() - a.y()*b.x();
        pos |= cross > 0;
        neg |= cross < 0;
    }
    return pos != neg;
}

EyeDiagramResult analyze(const QVector<double> &sig, double fs, const EyeDiagramConfig &c,
                         const QVector<double> *neg, const QVector<double> *clk)
{
    EyeDiagramResult r;
    const bool external = c.clockMode == EyeDiagramConfig::ExternalClock;
    auto fail = [&](const QString &why) { r.error = why; return r; };
    if (sig.size() < 16 || !std::isfinite(fs) || !(fs > 0) ||
        c.histWidth < 2 || c.histHeight < 2 || qint64(c.histWidth)*c.histHeight > 4194304 ||
        !(c.uiSpan >= 1 && c.uiSpan <= 10) || c.maxTraces < 1)
        return fail(QStringLiteral("请检查采样率、样点数及眼图尺寸"));
    if ((c.differential && (!neg || neg->size() != sig.size())) ||
        (external && (!clk || clk->size() != sig.size())))
        return fail(QStringLiteral("差分或外部时钟通道未同步采集"));
    QVector<double> data = sig;
    if (c.differential)
        for (int i = 0; i < sig.size(); ++i) data[i] -= neg->at(i);
    auto finite = [](double v) { return std::isfinite(v); };
    if (!std::all_of(data.cbegin(), data.cend(), finite) ||
        (external && !std::all_of(clk->cbegin(), clk->cend(), finite)))
        return fail(QStringLiteral("样点包含无效电压"));

    // Initialize the two NRZ centroids from deciles to reject rare spikes.
    QVector<double> levels;
    for (int i = 0; i < data.size(); i += qMax(1, int(data.size()) / 8192)) levels.append(data.at(i));
    std::sort(levels.begin(), levels.end());
    double mid = .5 * (levels[levels.size()/10] + levels[levels.size()*9/10]);
    for (int pass = 0; pass < 4; ++pass) {
        Stats low, high;
        for (double v : levels) (v < mid ? low : high).add(v);
        if (!low.n || !high.n) return fail(QStringLiteral("无法区分高低电平"));
        r.levelLow = low.mean;
        r.levelHigh = high.mean;
        mid = .5 * (low.mean + high.mean);
    }
    const auto transitions = edges(data, mid, .08*(r.levelHigh-r.levelLow), EyeDiagramConfig::Both);
    if (transitions.size() < 3) return fail(QStringLiteral("数据跳变不足"));
    QVector<double> ticks;
    double nominal = 0.0;
    if (external) {
        for (const auto &e : edges(*clk, c.extClockThresholdV, 0, c.extClockEdge))
            ticks.append(e.t);
    } else {
        if (c.autoBitRate || !(c.nominalBitRateHz > 0.0)) {
            nominal = estimateSamplesPerUi(transitions);
            if (!(nominal >= 2.0 && nominal <= data.size() / 2.0))
                return fail(QStringLiteral("无法自动估测速率，请检查信号跳变或手动输入标称速率"));
        } else {
            nominal = fs / c.nominalBitRateHz;
            if (!(nominal >= 2.0 && nominal <= data.size() / 2.0))
                return fail(QStringLiteral("每 UI 至少需两个采样点，请检查标称速率"));
        }
        // First-order phase loop anchored directly on transition crossings (0.0 UI).
        // Coast through runs without data transitions; bit centers land at t + 0.5 * dt.
        int next = 0;
        const double gain = qBound(.0001, c.pllBandwidthRatio, 1.0);
        for (double t = transitions.first().t; t < data.size(); t += nominal) {
            while (next < transitions.size() && transitions[next].t < t - nominal*.5) ++next;
            if (next < transitions.size() && transitions[next].t < t + nominal*.5)
                t += gain * (transitions[next++].t - t);
            ticks.append(t);
        }
    }
    if (ticks.size() < 4 || ticks.last() - ticks.first() < (ticks.size()-1)*1.99)
        return fail(QStringLiteral("时钟未锁定，请检查边沿、阈值与采样率"));

    r.histWidth = c.histWidth;
    r.histHeight = c.histHeight;
    r.uiSpan = c.uiSpan;
    const int start = qMax(0, int(ticks.size()) - qMin(c.maxTraces, int(ticks.size())) - 1);
    const double period = (ticks.last() - ticks[start]) / (ticks.size()-1-start);
    r.recoveredBitRateHz = fs / period;
    Stats lo, hi, jitter, rise, fall;
    const double center = .5*c.uiSpan;
    QVector<int> traces;
    int edge = 0;
    for (int k = start; k+1 < ticks.size(); ++k) {
        const double t = ticks[k], dt = ticks[k+1]-t;
        const double tc = t + .5*dt;
        if (tc - center*dt < 0 || tc + center*dt > data.size()-1) continue;
        traces.append(k);
        const double v = sample(data, tc);
        (v < mid ? lo : hi).add(v);
        while (edge < transitions.size() && transitions[edge].t < t - .5*dt) ++edge;
        while (edge < transitions.size() && transitions[edge].t < tc) {
            const auto &e = transitions[edge++];
            double phase = (e.t - t) / dt;
            phase -= std::round(phase);
            jitter.add(phase * period / fs);
            (e.rising ? rise : fall).add(e.t);
        }
    }
    if (!lo.n || !hi.n || jitter.n < 2)
        return fail(QStringLiteral("有效眼图不足，请检查速率、采样窗口或时钟相位"));
    r.totalTraces = traces.size();
    r.levelLow = lo.mean;
    r.levelHigh = hi.mean;
    const double swing = hi.mean-lo.mean;
    const double noise = lo.sigma()+hi.sigma();
    // Three-sigma interior boundaries, with a finite floor for noiseless fixtures.
    r.eyeHeightV = qMax(0.0, swing-3*noise);
    r.jitterPkPkSec = jitter.max-jitter.min;
    r.jitterRmsSec = jitter.sigma();
    r.eyeWidthSec = qMax(0.0, period/fs - 6*jitter.sigma());
    r.eyeWidthUi = r.eyeWidthSec*r.recoveredBitRateHz;
    r.qFactor = swing/qMax(noise, swing*1e-12);
    r.snrDb = 20*std::log10(swing / qMax(std::sqrt(2*(lo.m2/lo.n+hi.m2/hi.n)), swing*1e-12));

    // Intersection of averaged rising and falling waveforms near the UI boundary.
    r.crossingLevelV = mid;
    if (rise.n && fall.n) {
        double left = -.45, right = .45;
        for (int pass = 0; pass < 14; ++pass) {
            const double u = (left+right)*.5;
            Stats up, down;
            int i = 0;
            for (int k : traces) {
                const double t = ticks[k], dt = ticks[k+1]-t;
                while (i < transitions.size() && transitions[i].t < t-.5*dt) ++i;
                if (i < transitions.size() && transitions[i].t < t+.5*dt)
                    (transitions[i].rising ? up : down).add(sample(data, t+u*dt));
            }
            if (!up.n || !down.n) break;
            r.crossingLevelV = (up.mean+down.mean)*.5;
            if (up.mean < down.mean) left = u;
            else right = u;
        }
    }
    r.crossingPct = qBound(0.0, 100*(r.crossingLevelV-lo.mean)/swing, 100.0);
    r.maskEnabled = c.maskEnabled;
    if (c.maskEnabled) {
        r.maskPolygonUiV = computeHexMask(c, lo.mean, hi.mean);
        if (r.maskPolygonUiV.isEmpty()) return fail(QStringLiteral("模板宽高必须为正"));
    }
    const auto extrema = std::minmax_element(data.cbegin(), data.cend());
    r.vMin = *extrema.first - .1*swing;
    r.vMax = *extrema.second + .1*swing;
    r.histogram.fill(0, c.histWidth*c.histHeight);
    for (int k : traces) {
        const double t = ticks[k], dt = ticks[k+1]-t;
        // Count physical ADC samples and intersecting trace segments per central UI.
        if (c.maskEnabled) {
            const int iBegin = qMax(0, int(std::ceil(t)));
            const int iEnd = qMin(int(data.size()), int(std::ceil(ticks[k+1])));
            for (int i = iBegin; i < iEnd && i < ticks[k+1]; ++i) {
                const QPointF p0(center - 0.5 + (i - t) / dt, data.at(i));
                if (pointInHexMask(p0, r.maskPolygonUiV)) {
                    ++r.maskViolations;
                } else if (i + 1 < data.size()) {
                    const QPointF p1(center - 0.5 + (i + 1 - t) / dt, data.at(i + 1));
                    if (segmentIntersectsHexMask(p0, p1, r.maskPolygonUiV))
                        ++r.maskViolations;
                }
            }
        }
        int lastY = -1;
        for (int x = 0; x < c.histWidth; ++x) {
            const double u = x*c.uiSpan/(c.histWidth-1);
            const double v = sample(data, t+(u-center+.5)*dt);
            const int y = qBound(0, qRound((r.vMax-v)/(r.vMax-r.vMin)*(c.histHeight-1)), c.histHeight-1);
            if (lastY < 0) lastY = y;
            const int step = y > lastY ? 1 : -1;
            do {
                if (lastY != y) lastY += step;
                auto &hits = r.histogram[lastY*c.histWidth+x];
                r.maxHitCount = qMax(r.maxHitCount, ++hits);
            } while (lastY != y);
        }
    }
    r.maskPass = !r.maskViolations;
    return r;
}
}
