#include "eye_diagram_dock.h"
#include "scope_thread_pools.h"
#include "si_unit_input.h"
#include "smb_record_reader.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QGridLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QtConcurrentRun>
#include <cmath>

namespace {
QColor density(double t)
{
    static const QColor stops[] = {QColor("#174da3"), QColor("#00bcea"), QColor("#6bf4ed"),
                                   QColor("#ffbe48"), QColor("#fffde8")};
    const double pos = qBound(0.0, t, 1.0) * 4;
    const int i = qMin(3, int(pos));
    const double a = pos-i;
    auto blend = [a](int l, int h) { return qRound(l+(h-l)*a); };
    return QColor(blend(stops[i].red(), stops[i+1].red()),
                  blend(stops[i].green(), stops[i+1].green()),
                  blend(stops[i].blue(), stops[i+1].blue()));
}
QString si(double v, const QString &unit)
{
    return SiUnitParser::formatSiAuto(v, 1, unit, {}, 4);
}
}

class EyeCanvas final : public QWidget {
public:
    EyeCanvas() {
        setMinimumSize(305, 146);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }
    void setResult(const EyeDiagramResult &r) {
        m_result = r;
        m_image = {};
        if (r.error.isEmpty() && r.maxHitCount) {
            m_image = QImage(r.histWidth, r.histHeight, QImage::Format_RGB32);
            const double logMax = std::log1p(r.maxHitCount);
            for (int y = 0; y < r.histHeight; ++y) {
                auto *row = reinterpret_cast<QRgb *>(m_image.scanLine(y));
                for (int x = 0; x < r.histWidth; ++x) {
                    const auto hits = r.histogram[y*r.histWidth+x];
                    row[x] = hits ? density(std::log1p(hits)/logMax).rgb() : qRgb(4, 12, 23);
                }
            }
        }
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), QColor("#040c17"));
        const auto &r = m_result;
        if (m_image.isNull()) {
            p.setPen(QColor("#90abc6"));
            p.drawText(rect().adjusted(12, 0, -12, 0), Qt::AlignCenter | Qt::TextWordWrap,
                       r.error.isEmpty() ? QStringLiteral("等待连续样点") : r.error);
            return;
        }
        const QRectF g = QRectF(rect()).adjusted(64, 16, -21, -27);
        const auto x = [&](double ui) { return g.left()+ui/r.uiSpan*g.width(); };
        const auto y = [&](double v) { return g.top()+(r.vMax-v)/(r.vMax-r.vMin)*g.height(); };
        p.drawImage(g, m_image);
        const auto grid = QColor(120, 169, 210, 63);
        const auto ink = QColor("#95b6d3");
        for (int i = 0; i <= qRound(r.uiSpan*5); ++i) {
            const double px = x(.2*i);
            p.setPen(grid);
            p.drawLine(QPointF(px,g.top()), QPointF(px,g.bottom()));
            if (i%2 == 0 || g.width() > 470) {
                p.setPen(ink);
                p.drawText(QRectF(px-18,g.bottom()+3,36,20), Qt::AlignCenter,
                           QString::number(.2*i,'f',1));
            }
        }
        for (int i = 0; i <= 4; ++i) {
            const double v = r.vMin+(r.vMax-r.vMin)*i/4;
            p.setPen(grid);
            p.drawLine(QPointF(g.left(),y(v)), QPointF(g.right(),y(v)));
            p.setPen(ink);
            p.drawText(QRectF(0,y(v)-10,59,20), Qt::AlignRight | Qt::AlignVCenter,
                       QString::number(v,'g',3));
        }
        p.drawText(5, 13, QStringLiteral("V"));
        p.drawText(width()-16, height()-9, QStringLiteral("UI"));
        p.setPen(QPen(QColor(193, 218, 243, 154), 1, Qt::DashLine));
        p.drawLine(QPointF(g.left(),y(r.crossingLevelV)), QPointF(g.right(),y(r.crossingLevelV)));
        for (double delta : {-.5, 0., .5}) {
            const double cx = x(.5*r.uiSpan + delta);
            p.drawLine(QPointF(cx,g.top()), QPointF(cx,g.bottom()));
        }
        if (!r.maskEnabled) return;
        p.setClipRect(g);
        p.setRenderHint(QPainter::Antialiasing);
        QPolygonF poly;
        for (const auto &point : r.maskPolygonUiV) poly << QPointF(x(point.x()),y(point.y()));
        const QColor color(r.maskPass ? "#3ce7ac" : "#ff6479");
        p.setPen(QPen(color, 1.5));
        p.setBrush(QColor(color.red(), color.green(), color.blue(), 54));
        p.drawPolygon(poly);
        if (!r.maskPass) {
            p.save();
            QPainterPath clip;
            clip.addPolygon(poly);
            p.setClipPath(clip, Qt::IntersectClip);
            p.setPen(QPen(QColor("#ff4864"), 2));
            for (int j = 0; j < r.histHeight; ++j)
                for (int i = 0; i < r.histWidth; ++i)
                    if (r.histogram[j*r.histWidth+i])
                        p.drawPoint(QPointF(g.left()+(i+.5)*g.width()/r.histWidth,
                                            g.top()+(j+.5)*g.height()/r.histHeight));
            p.restore();
        }
        const QString label = r.maskPass ? QStringLiteral("MASK PASS")
                                         : QStringLiteral("MASK FAIL (%1)").arg(r.maskViolations);
        const int w = p.fontMetrics().horizontalAdvance(label)+18;
        const QRectF badge(g.right()-w-6, g.top()+5, w, 23);
        p.setBrush(QColor(7, 20, 31, 235));
        p.drawRoundedRect(badge, 4, 4);
        p.drawText(badge, Qt::AlignCenter, label);
    }
private:
    QImage m_image;
    EyeDiagramResult m_result;
};

EyeDiagramDock::EyeDiagramDock(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("eyeDiagramPanel"));
    setStyleSheet(QStringLiteral(
        "QWidget#eyeDiagramPanel, QWidget#eyeControls {background:#0b1524;}"
        "QLabel,QCheckBox {color:#bad1e6;}"
        "QComboBox,QDoubleSpinBox,QPushButton {background:#13243a;color:#ddf2ff;"
        "border:1px solid #2e4864; border-radius:3px; padding:3px; min-height:17px;}"
        "QPushButton:hover {border-color:#46c8f3;} QDoubleSpinBox:disabled,QComboBox:disabled {color:#55718d;}"));
    auto *layout = new QGridLayout(this);
    layout->setContentsMargins(6, 5, 6, 5);
    auto *controls = new QWidget;
    controls->setObjectName(QStringLiteral("eyeControls"));
    auto *grid = new QGridLayout(controls);
    grid->setContentsMargins(3, 2, 3, 2);
    grid->setSpacing(4);
    auto *scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setWidget(controls);
    layout->addWidget(scroll, 0, 0, 2, 1);
    m_canvas = new EyeCanvas;
    layout->addWidget(m_canvas, 0, 1);
    m_metrics = new QLabel;
    m_metrics->setWordWrap(true);
    m_metrics->setStyleSheet(QStringLiteral("color:#9ce6fa; padding:2px 5px;"));
    layout->addWidget(m_metrics, 1, 1);
    layout->setColumnStretch(1, 1);
    layout->setRowStretch(0, 1);

    auto changed = [this]() { clear(); requestRefresh(); };
    auto channel = [&](int &value) {
        auto *box = new QComboBox;
        for (int i = 0; i < 32; ++i) box->addItem(QStringLiteral("CH%1").arg(i));
        box->setCurrentIndex(value);
        connect(box, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                [&value, changed](int i) { value = i; changed(); });
        return box;
    };
    auto quantity = [&](double &value, double min, double max, const QString &unit) {
        auto *spin = new SiDoubleSpinBox(1.0, unit);
        spin->setDecimals(6);
        spin->setRange(min, max);
        spin->setSingleStep(unit == "Hz" ? 1e6 : .01);
        spin->setValue(value);
        spin->setKeyboardTracking(false);
        spin->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        connect(spin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
                [&value, changed](double v) { value = v; changed(); });
        return spin;
    };
    m_enabled = new QCheckBox(QStringLiteral("启用眼图"));
    m_enabled->setChecked(true);
    grid->addWidget(m_enabled, 0, 0);
    grid->addWidget(channel(m_config.sourceChannel), 0, 1);
    auto *diff = new QCheckBox(QStringLiteral("差分  −"));
    auto *neg = channel(m_config.diffNegChannel);
    neg->setEnabled(false);
    grid->addWidget(diff, 1, 0);
    grid->addWidget(neg, 1, 1);
    connect(diff, &QCheckBox::toggled, this, [this, neg, changed](bool on) {
        neg->setEnabled(on);
        m_config.differential = on;
        changed();
    });
    auto *mode = new QComboBox;
    mode->addItems({QStringLiteral("一阶 PLL CDR"), QStringLiteral("外部同步时钟")});
    grid->addWidget(new QLabel(QStringLiteral("时钟源")), 2, 0);
    grid->addWidget(mode, 2, 1);
    auto *rate = quantity(m_config.nominalBitRateHz, 1, 1e9, "Hz");
    auto *rateLabel = new QLabel(QStringLiteral("标称速率"));
    grid->addWidget(rateLabel, 3, 0);
    grid->addWidget(rate, 3, 1);
    auto *clk = channel(m_config.extClockChannel);
    auto *edge = new QComboBox;
    edge->addItems({QStringLiteral("上升沿"), QStringLiteral("下降沿"), QStringLiteral("双边沿")});
    grid->addWidget(clk, 4, 0);
    grid->addWidget(edge, 4, 1);
    auto *threshold = quantity(m_config.extClockThresholdV, -1000, 1000, "V");
    auto *thresholdLabel = new QLabel(QStringLiteral("时钟阈值"));
    grid->addWidget(thresholdLabel, 5, 0);
    grid->addWidget(threshold, 5, 1);
    auto setClockMode = [=](int index) {
        m_config.clockMode = index ? EyeDiagramConfig::ExternalClock : EyeDiagramConfig::SoftwarePllCdr;
        rateLabel->setVisible(!index);
        rate->setVisible(!index);
        clk->setVisible(index);
        edge->setVisible(index);
        threshold->setVisible(index);
        thresholdLabel->setVisible(index);
    };
    setClockMode(0);
    connect(mode, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [=](int i) { setClockMode(i); changed(); });
    connect(edge, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [=](int i) {
        m_config.extClockEdge = EyeDiagramConfig::Edge(i);
        changed();
    });
    auto *mask = new QCheckBox(QStringLiteral("六边形模板"));
    grid->addWidget(mask, 6, 0, 1, 2);
    auto *width = quantity(m_config.maskHalfWidthUi, .01, .5, "UI");
    auto *height = quantity(m_config.maskHalfHeightV, .000001, 1000, "V");
    width->setEnabled(false);
    height->setEnabled(false);
    grid->addWidget(new QLabel(QStringLiteral("半宽")), 7, 0);
    grid->addWidget(width, 7, 1);
    grid->addWidget(new QLabel(QStringLiteral("半高")), 8, 0);
    grid->addWidget(height, 8, 1);
    connect(mask, &QCheckBox::toggled, this, [=](bool on) {
        m_config.maskEnabled = on;
        width->setEnabled(on);
        height->setEnabled(on);
        changed();
    });
    auto *reset = new QPushButton(QStringLiteral("清零"));
    auto *refresh = new QPushButton(QStringLiteral("刷新"));
    grid->addWidget(reset, 9, 0);
    grid->addWidget(refresh, 9, 1);
    grid->setRowStretch(10, 1);
    grid->setColumnMinimumWidth(1, 123);
    scroll->setFixedWidth(qMax(244, grid->minimumSize().width()+24));
    connect(m_enabled, &QCheckBox::toggled, this, changed);
    connect(reset, &QPushButton::clicked, this, &EyeDiagramDock::clear);
    connect(refresh, &QPushButton::clicked, this, &EyeDiagramDock::requestRefresh);
    m_timer.setSingleShot(true);
    m_timer.setInterval(120);
    connect(&m_timer, &QTimer::timeout, this, [this]() {
        if (isVisible() && m_enabled->isChecked()) emit samplesRequested();
    });
    connect(&m_watcher, &QFutureWatcher<EyeDiagramResult>::finished, this, [this]() {
        m_busy = false;
        if (!m_discard) display(m_watcher.result());
        if (m_pending) requestRefresh();
    });
    clear();
}

void EyeDiagramDock::clear()
{
    m_timer.stop();
    m_discard = true;
    m_pending = false;
    display({});
}

void EyeDiagramDock::requestRefresh()
{
    if (!isVisible() || !m_enabled->isChecked()) return;
    if (m_busy) m_pending = true;
    else if (!m_timer.isActive()) m_timer.start();
}

void EyeDiagramDock::display(const EyeDiagramResult &r)
{
    m_canvas->setResult(r);
    if (!r.totalTraces || !r.error.isEmpty()) {
        m_metrics->setText(QStringLiteral("眼高 —    眼宽 —    抖动 Pk-Pk / RMS —    交叉点 —    Q —    恢复速率 —    叠加迹数 —"));
        return;
    }
    m_metrics->setText(QStringLiteral("眼高 %1    眼宽 %2 UI (%3)    抖动 Pk-Pk / RMS %4 / %5\n"
                                       "交叉点 %6%    Q 因子 %7    SNR %8 dB    恢复速率 %9    叠加迹数 %10")
       .arg(si(r.eyeHeightV, "V")).arg(r.eyeWidthUi,0,'f',3).arg(si(r.eyeWidthSec,"s"))
       .arg(si(r.jitterPkPkSec,"s")).arg(si(r.jitterRmsSec,"s")).arg(r.crossingPct,0,'f',1)
       .arg(r.qFactor,0,'g',4).arg(r.snrDb,0,'f',1).arg(si(r.recoveredBitRateHz,"Hz")).arg(r.totalTraces));
}

void EyeDiagramDock::analyzeWindow(WaveformModel *model, WaveformWidget *plot,
                                    const std::shared_ptr<const SmbReplayRecording> &record)
{
    if (!model || !plot) return;
    if (m_busy) { m_pending = true; return; }
    const auto cfg = m_config;
    const int channels[] = {cfg.sourceChannel, cfg.differential ? cfg.diffNegChannel : -1,
                            cfg.clockMode == EyeDiagramConfig::ExternalClock ? cfg.extClockChannel : -1};
    constexpr int maxPoints = 131072;
    struct Input {
        QVector<double> samples[3];
        double gain[3] = {};
        int channel[3] = {};
        quint32 mask = 0;
        quint64 first = 0, end = 0;
        double rate = 0;
    } input;
    auto error = [](const QString &why) { EyeDiagramResult result; result.error = why; return result; };
    for (int i = 0; i < 3; ++i) {
        if (i == 1 && !cfg.differential) continue;
        if (i == 2 && cfg.clockMode != EyeDiagramConfig::ExternalClock) continue;
        const int ch = input.channel[i] = channels[i];
        if (ch < 0) continue;
        if (ch >= model->numChannels() || (record && !(record->info.channelMask & (1u << ch)))) {
            display(error(QStringLiteral("未采集所选通道 CH%1").arg(ch)));
            return;
        }
        input.mask |= 1u << ch;
        if (record) {
            const auto &cd = model->channel(ch);
            input.gain[i] = cd.coupling == CouplingMode::GND ? 0 :
                            (cd.inverted ? -1.0 : 1.0) * (cd.probe > 0 ? cd.probe : 1.0);
        } else {
            double rate = 0;
            input.samples[i] = model->recentPhysicalSamples(ch, maxPoints, &rate, true);
            if (input.rate && rate != input.rate) {
                display(error(QStringLiteral("所选通道的采样率不一致")));
                return;
            }
            if (i == 0 || input.rate == 0) input.rate = rate;
        }
    }
    if (record) {
        auto range = plot->zoomEnabled() ? plot->zoomRecordPointRange()
                                         : plot->recordPointRange(WaveformWidget::MeasureRange::View);
        input.first = range.first;
        input.end = qMin(range.end, range.first + maxPoints);
        input.rate = record->info.effectiveSampleRateHz();
    }
    m_busy = true;
    m_pending = m_discard = false;
    auto *pool = record ? ScopeThreadPools::replayIoPool() : ScopeThreadPools::computePool();
    m_watcher.setFuture(QtConcurrent::run(pool, [input, record, cfg, error]() mutable {
        if (record) {
            const auto window = readSmbReplayWindow(*record, input.first, input.end, input.mask);
            if (!window.warning.isEmpty()) return error(window.warning);
            quint64 next = input.first;
            for (const auto &span : window.spans) {
                if (span.firstPoint != next || span.bucketPoints != 1)
                    return error(QStringLiteral("当前视窗包含数据缺口，请选择连续区域"));
                for (int i = 0; i < 3; ++i) {
                    const int ch = input.channel[i];
                    if (ch < 0) continue;
                    const double scale = record->info.channelScaleVPerLsb(ch)*input.gain[i];
                    const double offset = record->info.channelOffsetV(ch)*input.gain[i];
                    for (qint16 value : span.channels.at(ch)) input.samples[i].append(value*scale+offset);
                }
                next += span.pointCount;
            }
        }
        return EyeDiagramEngine::analyze(input.samples[0], input.rate, cfg, &input.samples[1], &input.samples[2]);
    }));
}
