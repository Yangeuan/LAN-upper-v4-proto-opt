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
    const double nominal = fs / (c.nominalBitRateHz > 0 ? c.nominalBitRateHz : fs / 10);
    if (external) {
        for (const auto &e : edges(*clk, c.extClockThresholdV, 0, c.extClockEdge))
            ticks.append(e.t);
    } else {
        if (!(nominal >= 2 && nominal <= data.size()/2.0))
            return fail(QStringLiteral("每 UI 至少需两个采样点，请检查标称速率"));
        // First-order phase loop. Coast through runs without data transitions.
        int next = 0;
        const double initialPhase = .4; // A 1-pole limited-edge NRZ transition crosses mid-level after about 0.4 UI.
        const double gain = qBound(.0001, c.pllBandwidthRatio, 1.0);
        for (double t = transitions.first().t - initialPhase*nominal; t < data.size(); t += nominal) {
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
            double phase = (e.t-t)/dt - .4;
            phase -= std::round(phase);
            jitter.add(phase*period/fs);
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
        // Count physical ADC samples once per central UI, independent of raster size.
        if (c.maskEnabled) {
            for (int i = int(std::ceil(t)); i < ticks[k+1]; ++i)
                if (pointInHexMask({center-(c.clockMode == EyeDiagramConfig::SoftwarePllCdr ? .9 : .5)+(i-t)/dt, data.at(i)}, r.maskPolygonUiV))
                    ++r.maskViolations;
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
