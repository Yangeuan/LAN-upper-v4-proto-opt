#include "eye_diagram_dock.h"
#include "scope_thread_pools.h"
#include "si_unit_input.h"
#include "smb_record_reader.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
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
    m_config.autoBitRate = true;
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
    int row = 0;
    m_enabled = new QCheckBox(QStringLiteral("启用眼图"));
    m_enabled->setChecked(true);
    m_srcBox = channel(m_config.sourceChannel);
    grid->addWidget(m_enabled, row, 0);
    grid->addWidget(m_srcBox, row, 1);
    ++row;

    m_diffBox = new QCheckBox(QStringLiteral("差分  −"));
    m_negBox = channel(m_config.diffNegChannel);
    m_negBox->setEnabled(false);
    grid->addWidget(m_diffBox, row, 0);
    grid->addWidget(m_negBox, row, 1);
    ++row;
    connect(m_diffBox, &QCheckBox::toggled, this, [this, changed](bool on) {
        m_negBox->setEnabled(on);
        m_config.differential = on;
        changed();
    });

    m_modeBox = new QComboBox;
    m_modeBox->addItems({QStringLiteral("一阶 PLL CDR"), QStringLiteral("外部同步时钟")});
    grid->addWidget(new QLabel(QStringLiteral("时钟源")), row, 0);
    grid->addWidget(m_modeBox, row, 1);
    ++row;

    m_autoRateBox = new QCheckBox(QStringLiteral("自动速率"));
    m_autoRateBox->setChecked(m_config.autoBitRate);
    auto *autoFillBtn = new QPushButton(QStringLiteral("自动"));
    autoFillBtn->setToolTip(QStringLiteral("使用当前自动估测的比特率填充标称速率"));
    grid->addWidget(m_autoRateBox, row, 0);
    grid->addWidget(autoFillBtn, row, 1);
    ++row;

    m_rateSpin = quantity(m_config.nominalBitRateHz, 1, 1e9, "Hz");
    m_rateSpin->setEnabled(!m_config.autoBitRate);
    auto *rateLabel = new QLabel(QStringLiteral("标称速率"));
    grid->addWidget(rateLabel, row, 0);
    grid->addWidget(m_rateSpin, row, 1);
    ++row;

    connect(m_autoRateBox, &QCheckBox::toggled, this, [this, changed](bool on) {
        m_config.autoBitRate = on;
        m_rateSpin->setEnabled(!on);
        changed();
    });
    connect(autoFillBtn, &QPushButton::clicked, this, [this, changed]() {
        if (m_lastResult.error.isEmpty() && m_lastResult.recoveredBitRateHz > 0.0) {
            m_config.nominalBitRateHz = m_lastResult.recoveredBitRateHz;
            const QSignalBlocker bRate(m_rateSpin);
            m_rateSpin->setValue(m_config.nominalBitRateHz);
            if (m_autoRateBox->isChecked()) {
                const QSignalBlocker bAuto(m_autoRateBox);
                m_autoRateBox->setChecked(false);
                m_config.autoBitRate = false;
                m_rateSpin->setEnabled(true);
            }
            changed();
        } else {
            m_config.autoBitRate = true;
            const QSignalBlocker bAuto(m_autoRateBox);
            m_autoRateBox->setChecked(true);
            m_rateSpin->setEnabled(false);
            changed();
        }
    });

    m_clkBox = channel(m_config.extClockChannel);
    m_edgeBox = new QComboBox;
    m_edgeBox->addItems({QStringLiteral("上升沿"), QStringLiteral("下降沿"), QStringLiteral("双边沿")});
    grid->addWidget(m_clkBox, row, 0);
    grid->addWidget(m_edgeBox, row, 1);
    ++row;

    m_thresholdSpin = quantity(m_config.extClockThresholdV, -1000, 1000, "V");
    auto *thresholdLabel = new QLabel(QStringLiteral("时钟阈值"));
    grid->addWidget(thresholdLabel, row, 0);
    grid->addWidget(m_thresholdSpin, row, 1);
    ++row;

    auto setClockMode = [=](int index) {
        const bool ext = (index != 0);
        m_config.clockMode = ext ? EyeDiagramConfig::ExternalClock : EyeDiagramConfig::SoftwarePllCdr;
        m_autoRateBox->setVisible(!ext);
        autoFillBtn->setVisible(!ext);
        rateLabel->setVisible(!ext);
        m_rateSpin->setVisible(!ext);
        m_clkBox->setVisible(ext);
        m_edgeBox->setVisible(ext);
        m_thresholdSpin->setVisible(ext);
        thresholdLabel->setVisible(ext);
    };
    setClockMode(0);
    connect(m_modeBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [=](int i) { setClockMode(i); changed(); });
    connect(m_edgeBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [=](int i) {
        m_config.extClockEdge = EyeDiagramConfig::Edge(i);
        changed();
    });

    m_maskBox = new QCheckBox(QStringLiteral("六边形模板"));
    grid->addWidget(m_maskBox, row, 0, 1, 2);
    ++row;
    m_maskWidthSpin = quantity(m_config.maskHalfWidthUi, .01, .5, "UI");
    m_maskHeightSpin = quantity(m_config.maskHalfHeightV, .000001, 1000, "V");
    m_maskWidthSpin->setEnabled(false);
    m_maskHeightSpin->setEnabled(false);
    grid->addWidget(new QLabel(QStringLiteral("半宽")), row, 0);
    grid->addWidget(m_maskWidthSpin, row, 1);
    ++row;
    grid->addWidget(new QLabel(QStringLiteral("半高")), row, 0);
    grid->addWidget(m_maskHeightSpin, row, 1);
    ++row;
    connect(m_maskBox, &QCheckBox::toggled, this, [=](bool on) {
        m_config.maskEnabled = on;
        m_maskWidthSpin->setEnabled(on);
        m_maskHeightSpin->setEnabled(on);
        changed();
    });
    auto *reset = new QPushButton(QStringLiteral("清零"));
    auto *refresh = new QPushButton(QStringLiteral("刷新"));
    grid->addWidget(reset, row, 0);
    grid->addWidget(refresh, row, 1);
    ++row;
    grid->setRowStretch(row, 1);
    grid->setColumnMinimumWidth(1, 123);
    scroll->setFixedWidth(qMax(244, grid->minimumSize().width()+24));
    connect(m_enabled, &QCheckBox::toggled, this, changed);
    connect(reset, &QPushButton::clicked, this, &EyeDiagramDock::clear);
    connect(refresh, &QPushButton::clicked, this, &EyeDiagramDock::requestRefresh);
    m_timer.setSingleShot(true);
    m_timer.setInterval(120);
    connect(&m_timer, &QTimer::timeout, this, [this]() {
        if (!m_shuttingDown && isVisible() && m_enabled->isChecked()) emit samplesRequested();
    });
    connect(&m_watcher, &QFutureWatcher<EyeDiagramResult>::finished, this, [this]() {
        m_busy = false;
        if (m_shuttingDown) return;
        if (!m_discard) display(m_watcher.result());
        if (m_pending) requestRefresh();
    });
    clear();
}

EyeDiagramDock::~EyeDiagramDock()
{
    shutdown();
}

void EyeDiagramDock::shutdown()
{
    m_shuttingDown = true;
    m_timer.stop();
    m_discard = true;
    m_pending = false;
    cancelActiveRun();
    if (m_watcher.isRunning()) {
        m_watcher.disconnect(this);
        m_watcher.waitForFinished();
    }
    m_busy = false;
}

void EyeDiagramDock::cancelActiveRun()
{
    if (m_cancel) m_cancel->store(true, std::memory_order_relaxed);
}

void EyeDiagramDock::syncControlsFromConfig()
{
    const QSignalBlocker b1(m_srcBox);
    const QSignalBlocker b2(m_diffBox);
    const QSignalBlocker b3(m_negBox);
    const QSignalBlocker b4(m_modeBox);
    const QSignalBlocker b5(m_autoRateBox);
    const QSignalBlocker b6(m_rateSpin);
    const QSignalBlocker b7(m_clkBox);
    const QSignalBlocker b8(m_edgeBox);
    const QSignalBlocker b9(m_thresholdSpin);
    const QSignalBlocker b10(m_maskBox);
    const QSignalBlocker b11(m_maskWidthSpin);
    const QSignalBlocker b12(m_maskHeightSpin);

    m_srcBox->setCurrentIndex(qBound(0, m_config.sourceChannel, 31));
    m_diffBox->setChecked(m_config.differential);
    m_negBox->setCurrentIndex(qBound(0, m_config.diffNegChannel, 31));
    m_negBox->setEnabled(m_config.differential);
    const bool ext = (m_config.clockMode == EyeDiagramConfig::ExternalClock);
    m_modeBox->setCurrentIndex(ext ? 1 : 0);
    m_autoRateBox->setChecked(m_config.autoBitRate);
    m_rateSpin->setValue(qBound(1.0, m_config.nominalBitRateHz, 1e9));
    m_rateSpin->setEnabled(!m_config.autoBitRate);
    m_clkBox->setCurrentIndex(qBound(0, m_config.extClockChannel, 31));
    m_edgeBox->setCurrentIndex(qBound(0, int(m_config.extClockEdge), 2));
    m_thresholdSpin->setValue(qBound(-1000.0, m_config.extClockThresholdV, 1000.0));
    m_maskBox->setChecked(m_config.maskEnabled);
    m_maskWidthSpin->setValue(qBound(0.01, m_config.maskHalfWidthUi, 0.5));
    m_maskHeightSpin->setValue(qBound(0.000001, m_config.maskHalfHeightV, 1000.0));
    m_maskWidthSpin->setEnabled(m_config.maskEnabled);
    m_maskHeightSpin->setEnabled(m_config.maskEnabled);
}

void EyeDiagramDock::setConfig(const EyeDiagramConfig &cfg)
{
    m_config = cfg;
    m_config.sourceChannel = qBound(0, m_config.sourceChannel, 31);
    m_config.diffNegChannel = qBound(0, m_config.diffNegChannel, 31);
    m_config.extClockChannel = qBound(0, m_config.extClockChannel, 31);
    m_config.nominalBitRateHz = qBound(1.0, m_config.nominalBitRateHz, 1e9);
    m_config.pllBandwidthRatio = qBound(0.0001, m_config.pllBandwidthRatio, 1.0);
    m_config.uiSpan = qBound(1.0, m_config.uiSpan, 10.0);
    m_config.maskHalfWidthUi = qBound(0.01, m_config.maskHalfWidthUi, 0.5);
    m_config.maskHalfHeightV = qBound(0.000001, m_config.maskHalfHeightV, 1000.0);
    // Toggle modeBox explicitly to refresh visibility without emitting redundant refresh.
    const bool ext = (m_config.clockMode == EyeDiagramConfig::ExternalClock);
    m_modeBox->setCurrentIndex(ext ? 1 : 0);
    syncControlsFromConfig();
    clear();
    requestRefresh();
}

void EyeDiagramDock::clear()
{
    m_timer.stop();
    m_discard = true;
    m_pending = false;
    cancelActiveRun();
    display({});
}

void EyeDiagramDock::requestRefresh()
{
    if (m_shuttingDown || !isVisible() || !m_enabled->isChecked()) return;
    if (m_busy) m_pending = true;
    else if (!m_timer.isActive()) m_timer.start();
}

void EyeDiagramDock::display(const EyeDiagramResult &r)
{
    m_lastResult = r;
    m_canvas->setResult(r);
    if (!r.totalTraces || !r.error.isEmpty()) {
        m_metrics->setText(QStringLiteral("眼高 —    眼宽 —    抖动 Pk-Pk / RMS —    交叉点 —    Q —    恢复速率 —    叠加迹数 —"));
        return;
    }
    if (m_config.autoBitRate && r.recoveredBitRateHz > 0.0 && m_rateSpin) {
        const QSignalBlocker b(m_rateSpin);
        m_rateSpin->setValue(qBound(1.0, r.recoveredBitRateHz, 1e9));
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
    if (m_shuttingDown || !model || !plot) return;
    if (m_busy) { m_pending = true; return; }
    const auto cfg = m_config;
    const int channels[] = {cfg.sourceChannel, cfg.differential ? cfg.diffNegChannel : -1,
                            cfg.clockMode == EyeDiagramConfig::ExternalClock ? cfg.extClockChannel : -1};
    constexpr int maxReplayPoints = 131072;
    struct Input {
        QVector<double> samples[3];
        double gain[3] = {};
        int channel[3] = {-1, -1, -1};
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
            const auto &completed = model->completedCapture();
            const double estRate = (completed.received && completed.sampleRate > 0)
                ? double(completed.sampleRate) : model->channel(ch).sampleRate;
            const int liveCap = (estRate > 0.0 && estRate <= 2e6) ? 65536 : 131072;
            double rate = 0;
            input.samples[i] = model->recentPhysicalSamples(ch, liveCap, &rate, true);
            if (rate > 0.0 && rate <= 2e6 && input.samples[i].size() > 65536)
                input.samples[i] = input.samples[i].mid(input.samples[i].size() - 65536);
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
        input.end = qMin(range.end, range.first + maxReplayPoints);
        if (input.first >= input.end) {
            display(error(QStringLiteral("当前回放视窗无可用样点")));
            return;
        }
        input.rate = record->info.effectiveSampleRateHz();
    }
    m_cancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_cancel;
    m_busy = true;
    m_pending = m_discard = false;
    auto *pool = record ? ScopeThreadPools::replayIoPool() : ScopeThreadPools::computePool();
    m_watcher.setFuture(QtConcurrent::run(pool, [input, record, cfg, cancel, error]() mutable {
        if (cancel->load(std::memory_order_relaxed)) return EyeDiagramResult{};
        if (record) {
            const int estPts = int(qMin<quint64>(input.end - input.first, maxReplayPoints));
            for (int i = 0; i < 3; ++i)
                if (input.channel[i] >= 0) input.samples[i].reserve(estPts);
            const auto window = readSmbReplayWindow(*record, input.first, input.end, input.mask, 0, cancel.get());
            if (window.cancelled || cancel->load(std::memory_order_relaxed)) return EyeDiagramResult{};
            if (!window.warning.isEmpty()) return error(window.warning);
            quint64 next = input.first;
            for (const auto &span : window.spans) {
                if (cancel->load(std::memory_order_relaxed)) return EyeDiagramResult{};
                if (span.firstPoint != next || span.bucketPoints != 1)
                    return error(QStringLiteral("当前视窗包含数据缺口，请选择连续区域"));
                for (int i = 0; i < 3; ++i) {
                    const int ch = input.channel[i];
                    if (ch < 0) continue;
                    const double scale = record->info.channelScaleVPerLsb(ch)*input.gain[i];
                    const double offset = record->info.channelOffsetV(ch)*input.gain[i];
                    const auto &src = span.channels.at(ch);
                    auto &dst = input.samples[i];
                    for (qint16 value : src) dst.append(value*scale+offset);
                }
                next += span.pointCount;
            }
        }
        if (cancel->load(std::memory_order_relaxed)) return EyeDiagramResult{};
        return EyeDiagramEngine::analyze(input.samples[0], input.rate, cfg,
                                         input.channel[1] >= 0 ? &input.samples[1] : nullptr,
                                         input.channel[2] >= 0 ? &input.samples[2] : nullptr);
    }));
}
