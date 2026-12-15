#include "parameterpanel.h"
#include "scope_quick_bar.h"
#include "waveformmodel.h"
#include "waveformwidget.h"

#include <QAbstractItemView>
#include <QBoxLayout>
#include <QButtonGroup>
#include <QCheckBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <cmath>

namespace {

class ResponsiveCardsPage final : public QWidget
{
public:
    explicit ResponsiveCardsPage(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setStyleSheet(QStringLiteral("QWidget { background:transparent; }"));
        m_outer = new QVBoxLayout(this);
        m_outer->setContentsMargins(6, 6, 6, 6);
        m_outer->setSpacing(6);

        m_cardsWrap = new QWidget(this);
        m_cardsLay = new QBoxLayout(QBoxLayout::TopToBottom, m_cardsWrap);
        m_cardsLay->setContentsMargins(0, 0, 0, 0);
        m_cardsLay->setSpacing(6);
        m_outer->addWidget(m_cardsWrap);
        m_outer->addStretch(1);
    }

    void addHeaderBanner(QWidget *w)
    {
        m_outer->insertWidget(0, w);
    }

    void addCard(QWidget *card)
    {
        m_cards.append(card);
        m_cardsLay->addWidget(card, 1, Qt::AlignTop);
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        const bool wide = (width() >= 760 && width() > height() * 13 / 10);
        const auto dir = wide ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom;
        if (m_cardsLay->direction() != dir) {
            m_cardsLay->setDirection(dir);
            for (QWidget *c : m_cards) {
                if (!c) continue;
                c->setMinimumWidth(wide ? 235 : 0);
                m_cardsLay->setAlignment(c, wide ? Qt::Alignment(Qt::AlignTop) : Qt::Alignment());
            }
        }
    }

private:
    QVBoxLayout *m_outer = nullptr;
    QWidget *m_cardsWrap = nullptr;
    QBoxLayout *m_cardsLay = nullptr;
    QList<QWidget *> m_cards;
};

class KnobStepSpinBox : public QDoubleSpinBox
{
public:
    using QDoubleSpinBox::QDoubleSpinBox;

    void stepBy(int steps) override
    {
        const double direction = steps > 0 ? 1.0 : -1.0;
        double val = qMax(qMax(1e-9, minimum()), value());
        for (int i = 0; i < std::abs(steps); ++i) {
            const double decade = std::pow(10.0, std::floor(std::log10(val)));
            const double limit = val * (1.0 + direction * 1e-9);
            double next = steps > 0 ? maximum() : minimum();
            for (double multiplier : {0.5, 1.0, 2.0, 5.0, 10.0, 20.0}) {
                const double candidate = multiplier * decade;
                if (steps > 0 && candidate > limit) next = qMin(next, candidate);
                if (steps < 0 && candidate < limit) next = qMax(next, candidate);
            }
            val = next;
        }
        setValue(val);
    }
};

class CompactFreqSpinBox final : public QDoubleSpinBox
{
public:
    using QDoubleSpinBox::QDoubleSpinBox;

    QSize sizeHint() const override
    {
        return QSize(130, QDoubleSpinBox::sizeHint().height());
    }

    QSize minimumSizeHint() const override
    {
        return QSize(92, QDoubleSpinBox::minimumSizeHint().height());
    }
};

class ResponsiveFftControlsBox final : public QWidget
{
public:
    enum class LayoutMode { None, Narrow, Medium, Wide };

    struct Widgets {
        QLabel *lblSrc = nullptr;
        QLabel *lblWin = nullptr;
        QLabel *lblUnit = nullptr;
        QLabel *lblPts = nullptr;
        QLabel *lblStart = nullptr;
        QLabel *lblStop = nullptr;
        QComboBox *src = nullptr;
        QComboBox *win = nullptr;
        QComboBox *unit = nullptr;
        QComboBox *pts = nullptr;
        QDoubleSpinBox *startHz = nullptr;
        QDoubleSpinBox *stopHz = nullptr;
        QPushButton *fullRange = nullptr;
    };

    explicit ResponsiveFftControlsBox(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("fftConfigBox"));
        setStyleSheet(QStringLiteral("background:transparent;"));
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        m_root = new QVBoxLayout(this);
        m_root->setContentsMargins(0, 0, 0, 0);
        m_root->setSpacing(5);
    }

    void setWidgets(const Widgets &w)
    {
        m_w = w;
        applyMode(LayoutMode::Narrow);
    }

    QSize minimumSizeHint() const override
    {
        // 始终允许容器缩窄并自动切回竖排表单，避免宽排最小宽度锁死导致控件重叠/裁剪
        const int h = m_root ? m_root->minimumSize().height() : 64;
        return QSize(210, h);
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        updateModeForWidth(width());
    }

    void showEvent(QShowEvent *event) override
    {
        QWidget::showEvent(event);
        updateModeForWidth(width());
    }

private:
    static void clearLayout(QLayout *lay)
    {
        if (!lay) return;
        while (QLayoutItem *item = lay->takeAt(0)) {
            if (QLayout *child = item->layout())
                clearLayout(child);
            delete item;
        }
    }

    void updateModeForWidth(int w)
    {
        if (w <= 0) return;
        LayoutMode target = LayoutMode::Narrow;
        if (w >= 620) target = LayoutMode::Wide;
        else if (w >= 420) target = LayoutMode::Medium;
        if (target != m_mode)
            applyMode(target);
    }

    void applyMode(LayoutMode mode)
    {
        if (!m_w.src || mode == m_mode) return;
        m_mode = mode;
        clearLayout(m_root);

        const bool narrow = (mode == LayoutMode::Narrow);
        const bool wide = (mode == LayoutMode::Wide);

        m_w.lblSrc->setText(QStringLiteral("通道"));
        m_w.lblWin->setText(QStringLiteral("窗函数"));
        m_w.lblUnit->setText(narrow ? QStringLiteral("垂直刻度") : QStringLiteral("刻度"));
        m_w.lblPts->setText(narrow ? QStringLiteral("FFT 点数") : QStringLiteral("点数"));
        m_w.lblStart->setText(narrow ? QStringLiteral("起始频率") : QStringLiteral("频段"));
        m_w.lblStop->setText(narrow ? QStringLiteral("截止频率") : QStringLiteral("~"));

        const Qt::Alignment labelAlign = narrow
            ? (Qt::AlignRight | Qt::AlignVCenter)
            : (Qt::AlignLeft | Qt::AlignVCenter);
        for (QLabel *l : {m_w.lblSrc, m_w.lblWin, m_w.lblUnit, m_w.lblPts, m_w.lblStart, m_w.lblStop})
            l->setAlignment(labelAlign);

        // 宽排限制单控件上限避免超宽屏过度拉伸，窄/中排铺满列宽
        m_w.src->setMaximumWidth(wide ? 130 : QWIDGETSIZE_MAX);
        m_w.win->setMaximumWidth(wide ? 160 : QWIDGETSIZE_MAX);
        m_w.unit->setMaximumWidth(wide ? 160 : QWIDGETSIZE_MAX);
        m_w.pts->setMaximumWidth(wide ? 180 : QWIDGETSIZE_MAX);
        m_w.startHz->setMaximumWidth(wide ? 180 : QWIDGETSIZE_MAX);
        m_w.stopHz->setMaximumWidth(wide ? 180 : QWIDGETSIZE_MAX);

        if (mode == LayoutMode::Narrow) {
            auto *grid = new QGridLayout;
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setHorizontalSpacing(6);
            grid->setVerticalSpacing(5);
            grid->setColumnStretch(0, 0);
            grid->setColumnStretch(1, 1);
            grid->setColumnStretch(2, 0);

            grid->addWidget(m_w.lblSrc,    0, 0);
            grid->addWidget(m_w.src,       0, 1, 1, 2);
            grid->addWidget(m_w.lblWin,    1, 0);
            grid->addWidget(m_w.win,       1, 1, 1, 2);
            grid->addWidget(m_w.lblUnit,   2, 0);
            grid->addWidget(m_w.unit,      2, 1, 1, 2);
            grid->addWidget(m_w.lblPts,    3, 0);
            grid->addWidget(m_w.pts,       3, 1, 1, 2);
            grid->addWidget(m_w.lblStart,  4, 0);
            grid->addWidget(m_w.startHz,   4, 1, 1, 2);
            grid->addWidget(m_w.lblStop,   5, 0);
            grid->addWidget(m_w.stopHz,    5, 1);
            grid->addWidget(m_w.fullRange, 5, 2);
            m_root->addLayout(grid);
        } else if (mode == LayoutMode::Medium) {
            auto *grid = new QGridLayout;
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setHorizontalSpacing(6);
            grid->setVerticalSpacing(5);
            grid->setColumnStretch(1, 1);
            grid->setColumnStretch(3, 1);

            grid->addWidget(m_w.lblSrc,  0, 0);
            grid->addWidget(m_w.src,     0, 1);
            grid->addWidget(m_w.lblWin,  0, 2);
            grid->addWidget(m_w.win,     0, 3);
            grid->addWidget(m_w.lblUnit, 1, 0);
            grid->addWidget(m_w.unit,    1, 1);
            grid->addWidget(m_w.lblPts,  1, 2);
            grid->addWidget(m_w.pts,     1, 3);
            m_root->addLayout(grid);

            auto *freqRow = new QHBoxLayout;
            freqRow->setContentsMargins(0, 0, 0, 0);
            freqRow->setSpacing(6);
            freqRow->addWidget(m_w.lblStart);
            freqRow->addWidget(m_w.startHz, 1);
            freqRow->addWidget(m_w.lblStop);
            freqRow->addWidget(m_w.stopHz, 1);
            freqRow->addWidget(m_w.fullRange, 0);
            m_root->addLayout(freqRow);
        } else {
            auto *row1 = new QHBoxLayout;
            row1->setContentsMargins(0, 0, 0, 0);
            row1->setSpacing(6);
            row1->addWidget(m_w.lblSrc);
            row1->addWidget(m_w.src, 2);
            row1->addSpacing(4);
            row1->addWidget(m_w.lblWin);
            row1->addWidget(m_w.win, 3);
            row1->addSpacing(4);
            row1->addWidget(m_w.lblUnit);
            row1->addWidget(m_w.unit, 3);
            row1->addSpacing(4);
            row1->addWidget(m_w.lblPts);
            row1->addWidget(m_w.pts, 4);
            row1->addSpacerItem(new QSpacerItem(0, 0, QSizePolicy::Expanding, QSizePolicy::Minimum));
            m_root->addLayout(row1);

            auto *row2 = new QHBoxLayout;
            row2->setContentsMargins(0, 0, 0, 0);
            row2->setSpacing(6);
            row2->addWidget(m_w.lblStart);
            row2->addWidget(m_w.startHz, 1);
            row2->addWidget(m_w.lblStop);
            row2->addWidget(m_w.stopHz, 1);
            row2->addWidget(m_w.fullRange, 0);
            row2->addSpacerItem(new QSpacerItem(0, 0, QSizePolicy::Expanding, QSizePolicy::Minimum));
            m_root->addLayout(row2);
        }

        m_root->activate();
        updateGeometry();
        for (QWidget *p = parentWidget(); p; p = p->parentWidget()) {
            p->updateGeometry();
            if (p->layout()) p->layout()->invalidate();
            if (p->objectName() == QLatin1String("spectrumSideTabs")) break;
        }
    }

    QVBoxLayout *m_root = nullptr;
    Widgets m_w;
    LayoutMode m_mode = LayoutMode::None;
};

void populate32Channels(QComboBox *combo)
{
    for (int ch = 0; ch < 32; ++ch)
        combo->addItem(QStringLiteral("CH%1").arg(ch));
}

QString segStyle(size_t index, size_t count,
                 const QString &checkedBg = QStringLiteral("#133248"),
                 const QString &checkedBorder = QStringLiteral("#38BDF8"),
                 const QString &checkedFg = QStringLiteral("#E0F4FF"))
{
    QString radius;
    if (count > 1) {
        if (index == 0) {
            radius = QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px;"
                                    " border-top-right-radius:0; border-bottom-right-radius:0; border-right:none;");
        } else if (index == count - 1) {
            radius = QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px;"
                                    " border-top-left-radius:0; border-bottom-left-radius:0; border-left:none;");
        } else {
            radius = QStringLiteral("border-radius:0;");
        }
    } else {
        radius = QStringLiteral("border-radius:4px;");
    }
    return QStringLiteral(
        "QPushButton { background:#0F1722; color:#94A3B8; border:1px solid #26374D;"
        " padding:3px 6px; min-height:22px; font-size:11px; %1 }"
        "QPushButton:hover:enabled { border-color:#38BDF8; color:#F1F5F9; }"
        "QPushButton:checked { background:%2; border-color:%3; color:%4; font-weight:bold; }"
        "QPushButton:disabled { color:#4E5E72; border-color:#1C2736; background:#0B111A; }")
        .arg(radius, checkedBg, checkedBorder, checkedFg);
}

QString industrialToggleStyle(const QString &accent = QStringLiteral("#38BDF8"),
                              const QString &bg = QStringLiteral("#133248"))
{
    return QStringLiteral(
        "QPushButton { background:#101926; color:#94A3B8; border:1px solid #26374D;"
        " border-left:3px solid #26374D; border-radius:4px; padding:5px 8px; text-align:left; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:%1; color:#F1F5F9; }"
        "QPushButton:checked { background:%2; border-color:#38BDF8; border-left:3px solid %1;"
        " color:#E0F4FF; font-weight:bold; }"
        "QPushButton:disabled { color:#4E5E72; border-color:#1C2736; border-left:3px solid #1C2736; background:#0B111A; }")
        .arg(accent, bg);
}

class TriggerDiagramWidget final : public QWidget
{
public:
    explicit TriggerDiagramWidget(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setFixedHeight(62);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

    void setState(int mode, int srcCh, int edge, double levelV, double minUs, double maxUs)
    {
        if (m_mode == mode && m_srcCh == srcCh && m_edge == edge &&
            qFuzzyCompare(1.0 + m_levelV, 1.0 + levelV) &&
            qFuzzyCompare(1.0 + m_minUs, 1.0 + minUs) &&
            qFuzzyCompare(1.0 + m_maxUs, 1.0 + maxUs)) {
            return;
        }
        m_mode = mode;
        m_srcCh = srcCh;
        m_edge = edge;
        m_levelV = levelV;
        m_minUs = minUs;
        m_maxUs = maxUs;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(QColor(0x1E, 0x2F, 0x44), 1.0));
        p.setBrush(QColor(0x07, 0x0C, 0x14));
        p.drawRoundedRect(r, 6.0, 6.0);

        const QRectF plot = r.adjusted(8.0, 7.0, -8.0, -18.0);
        // 细暗网格
        p.setPen(QPen(QColor(0x15, 0x22, 0x33), 1.0));
        p.drawLine(QPointF(plot.left(), plot.center().y()), QPointF(plot.right(), plot.center().y()));
        p.drawLine(QPointF(plot.center().x(), plot.top()), QPointF(plot.center().x(), plot.bottom()));

        const QColor chCol = WaveformModel::defaultColor(m_srcCh);
        const QColor trigAmber(0xFB, 0xBF, 0x24);

        if (m_mode == 0) {
            // 软件自由触发：绘制柔和正弦波
            QPainterPath path;
            const int steps = 48;
            for (int i = 0; i <= steps; ++i) {
                const qreal t = qreal(i) / steps;
                const qreal x = plot.left() + t * plot.width();
                const qreal y = plot.center().y() - std::sin(t * 2.0 * 3.14159265358979323846 * 2.0) * (plot.height() * 0.38);
                if (i == 0) path.moveTo(x, y);
                else path.lineTo(x, y);
            }
            p.setPen(QPen(QColor(0x38, 0xBD, 0xF8), 1.6));
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);
        } else if (m_mode == 1) {
            // 边沿触发：上升沿或下降沿穿越触发虚线
            const qreal trigY = plot.center().y();
            p.setPen(QPen(trigAmber, 1.0, Qt::DashLine));
            p.drawLine(QPointF(plot.left(), trigY), QPointF(plot.right(), trigY));

            const bool falling = (m_edge == 1);
            QPainterPath path;
            const int steps = 56;
            for (int i = 0; i <= steps; ++i) {
                const qreal t = qreal(i) / steps;
                const qreal x = plot.left() + t * plot.width();
                const qreal phase = (t - 0.5) * 2.0 * 3.14159265358979323846 * 1.4;
                const qreal wave = std::sin(phase) * (falling ? -1.0 : 1.0);
                const qreal y = trigY - wave * (plot.height() * 0.42);
                if (i == 0) path.moveTo(x, y);
                else path.lineTo(x, y);
            }
            p.setPen(QPen(chCol, 1.8));
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);

            // 触发交叉点高光圆与方向箭头
            const QPointF hit(plot.center().x(), trigY);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0xFB, 0xBF, 0x24, 65));
            p.drawEllipse(hit, 7.0, 7.0);
            p.setBrush(trigAmber);
            p.drawEllipse(hit, 3.3, 3.3);
        } else {
            // 脉宽触发：正脉冲或负脉冲 + 脉宽括弧
            const qreal trigY = plot.center().y();
            p.setPen(QPen(trigAmber, 1.0, Qt::DashLine));
            p.drawLine(QPointF(plot.left(), trigY), QPointF(plot.right(), trigY));

            const bool neg = (m_edge == 1);
            const qreal yBase = neg ? (plot.top() + 3.0) : (plot.bottom() - 3.0);
            const qreal yPeak = neg ? (plot.bottom() - 3.0) : (plot.top() + 3.0);
            const qreal x1 = plot.left() + plot.width() * 0.30;
            const qreal x2 = plot.left() + plot.width() * 0.70;
            QPainterPath path;
            path.moveTo(plot.left(), yBase);
            path.lineTo(x1 - 3.0, yBase);
            path.lineTo(x1 + 3.0, yPeak);
            path.lineTo(x2 - 3.0, yPeak);
            path.lineTo(x2 + 3.0, yBase);
            path.lineTo(plot.right(), yBase);
            p.setPen(QPen(chCol, 1.8));
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);

            // 触发点与宽度标尺
            p.setPen(QPen(trigAmber, 1.2));
            p.drawLine(QPointF(x1, trigY), QPointF(x2, trigY));
            p.setPen(Qt::NoPen);
            p.setBrush(trigAmber);
            p.drawEllipse(QPointF(x2, trigY), 3.3, 3.3);
        }

        // 底部摘要文字
        QFont f(QStringLiteral("Consolas"));
        f.setPixelSize(10);
        p.setFont(f);
        QString desc;
        if (m_mode == 0) {
            desc = QStringLiteral("软件自由触发 · 连续刷新");
        } else if (m_mode == 1) {
            desc = QStringLiteral("CH%1 %2 穿越 %3 V")
                       .arg(m_srcCh)
                       .arg(m_edge == 1 ? QStringLiteral("↓ 下降沿") : QStringLiteral("↑ 上升沿"))
                       .arg(m_levelV, 0, 'f', 3);
        } else {
            desc = QStringLiteral("CH%1 %2 %3~%4 µs @ %5 V")
                       .arg(m_srcCh)
                       .arg(m_edge == 1 ? QStringLiteral("负脉宽") : QStringLiteral("正脉宽"))
                       .arg(m_minUs, 0, 'f', 1)
                       .arg(m_maxUs, 0, 'f', 1)
                       .arg(m_levelV, 0, 'f', 2);
        }
        p.setPen(m_mode == 0 ? QColor(0x7D, 0xD3, 0xFC) : trigAmber);
        p.drawText(QRectF(r.left() + 8.0, r.bottom() - 16.0, r.width() - 16.0, 14.0),
                   Qt::AlignVCenter | Qt::AlignLeft, desc);
    }

private:
    int m_mode = 0;
    int m_srcCh = 0;
    int m_edge = 0;
    double m_levelV = 0.0;
    double m_minUs = 1.0;
    double m_maxUs = 100.0;
};

} // namespace

ParameterPanel::ParameterPanel(QWidget *parent)
    : QWidget(parent)
{
    m_acqDisplayPane = buildAcqDisplayPane();
    m_mathPane = buildMathPane();
    buildFftControls();
    auto *cursorScroll = new QScrollArea(this);
    cursorScroll->setWidgetResizable(true);
    cursorScroll->setFrameShape(QFrame::NoFrame);
    cursorScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    cursorScroll->setMinimumWidth(272);
    auto *cursorPage = new ResponsiveCardsPage(cursorScroll);
    m_cursorGroup = buildCursorGroup();
    cursorPage->addCard(m_cursorGroup);
    cursorScroll->setWidget(cursorPage);
    m_cursorPane = cursorScroll;
    setMode(Mode::Scope);
    hide();
}

QGroupBox *ParameterPanel::buildTriggerGroup()
{
    auto *box = new QGroupBox(QStringLiteral("触发配置"), this);
    auto *form = new QFormLayout(box);
    form->setContentsMargins(8, 10, 8, 8);
    form->setVerticalSpacing(6);

    auto *diagram = new TriggerDiagramWidget(box);
    m_trigDiagram = diagram;
    form->addRow(diagram);

    m_trigModeWrap = new QWidget(box);
    m_trigModeWrap->setObjectName(QStringLiteral("triggerModeWrap"));
    auto *tmLay = new QHBoxLayout(m_trigModeWrap);
    tmLay->setContentsMargins(0, 0, 0, 0);
    tmLay->setSpacing(0);
    auto *tmGroup = new QButtonGroup(m_trigModeWrap);
    static const char *kTmLabels[] = {"软件", "边沿", "脉宽"};
    for (int i = 0; i < 3; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kTmLabels[i]), m_trigModeWrap);
        btn->setObjectName(QStringLiteral("triggerModeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segStyle(size_t(i), 3));
        tmGroup->addButton(btn, i);
        tmLay->addWidget(btn, 1);
        m_trigModeBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_trigModeIndex = i;
            m_triggerInputs->setVisible(i > 0);
            m_pulseRangeRow->setVisible(i == 2);
            if (m_pulseRangeLabel) m_pulseRangeLabel->setVisible(i == 2);
            updateEdgeButtons(i);
            refreshTriggerDiagram();
            if (!m_updating) emit requestTrigModeChanged(i);
        });
    }
    m_trigModeBtns[0]->setChecked(true);
    form->addRow(QStringLiteral("方式"), m_trigModeWrap);

    m_triggerInputs = new QWidget(box);
    auto *inputs = new QFormLayout(m_triggerInputs);
    inputs->setContentsMargins(0, 0, 0, 0);
    inputs->setVerticalSpacing(5);

    auto *tpWrap = new QWidget(m_triggerInputs);
    auto *tpLay = new QHBoxLayout(tpWrap);
    tpLay->setContentsMargins(0, 0, 0, 0);
    tpLay->setSpacing(0);
    auto *tpGroup = new QButtonGroup(tpWrap);
    static const char *kPolicyLabels[] = {"正常", "自动"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kPolicyLabels[i]), tpWrap);
        btn->setObjectName(QStringLiteral("triggerPolicyBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segStyle(size_t(i), 2));
        tpGroup->addButton(btn, i);
        tpLay->addWidget(btn, 1);
        m_trigPolicyBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_trigPolicyIndex = i;
            if (!m_updating) emit requestTriggerPolicyChanged(i == 1);
        });
    }
    m_trigPolicyBtns[0]->setChecked(true);
    inputs->addRow(QStringLiteral("运行策略"), tpWrap);

    m_srcCombo = new QComboBox(m_triggerInputs);
    m_srcCombo->setObjectName(QStringLiteral("triggerSource"));
    m_srcCombo->setMaxVisibleItems(16);
    for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch) m_srcCombo->addItem(QStringLiteral("CH%1").arg(ch));
    inputs->addRow(QStringLiteral("触发源"), m_srcCombo);

    auto *edgeWrap = new QWidget(m_triggerInputs);
    auto *edgeLay = new QHBoxLayout(edgeWrap);
    edgeLay->setContentsMargins(0, 0, 0, 0);
    edgeLay->setSpacing(0);
    auto *edgeGroup = new QButtonGroup(edgeWrap);
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(edgeWrap);
        btn->setObjectName(QStringLiteral("triggerEdgeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segStyle(size_t(i), 2));
        edgeGroup->addButton(btn, i);
        edgeLay->addWidget(btn, 1);
        m_trigEdgeBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_trigEdgeIndex = i;
            refreshTriggerDiagram();
            if (!m_updating) emit requestTrigEdgeChanged(i);
        });
    }
    m_trigEdgeBtns[0]->setChecked(true);
    updateEdgeButtons(0);
    inputs->addRow(QStringLiteral("条件"), edgeWrap);

    m_pulseRangeRow = new QWidget(m_triggerInputs);
    m_pulseRangeRow->setObjectName(QStringLiteral("pulseRangeRow"));
    auto *prLayout = new QHBoxLayout(m_pulseRangeRow);
    prLayout->setContentsMargins(0, 0, 0, 0);
    prLayout->setSpacing(4);
    m_pulseMinSpin = new QDoubleSpinBox(m_pulseRangeRow);
    m_pulseMinSpin->setObjectName(QStringLiteral("pulseMinUs"));
    m_pulseMinSpin->setRange(0.1, 6553.5);
    m_pulseMinSpin->setDecimals(1);
    m_pulseMinSpin->setValue(1.0);
    m_pulseMinSpin->setSuffix(QStringLiteral(" µs"));
    m_pulseMinSpin->setKeyboardTracking(false);
    m_pulseMaxSpin = new QDoubleSpinBox(m_pulseRangeRow);
    m_pulseMaxSpin->setObjectName(QStringLiteral("pulseMaxUs"));
    m_pulseMaxSpin->setRange(0.1, 6553.5);
    m_pulseMaxSpin->setDecimals(1);
    m_pulseMaxSpin->setValue(100.0);
    m_pulseMaxSpin->setSuffix(QStringLiteral(" µs"));
    m_pulseMaxSpin->setKeyboardTracking(false);
    prLayout->addWidget(m_pulseMinSpin, 1);
    prLayout->addWidget(new QLabel(QStringLiteral("~"), m_pulseRangeRow));
    prLayout->addWidget(m_pulseMaxSpin, 1);
    inputs->addRow(QStringLiteral("脉宽区间"), m_pulseRangeRow);
    m_pulseRangeLabel = inputs->labelForField(m_pulseRangeRow);
    m_pulseRangeRow->hide();
    if (m_pulseRangeLabel) m_pulseRangeLabel->hide();

    auto *level = new QWidget(m_triggerInputs);
    auto *levelLayout = new QHBoxLayout(level);
    levelLayout->setContentsMargins(0, 0, 0, 0);
    levelLayout->setSpacing(3);
    auto *lower = new QPushButton(QStringLiteral("−"), level);
    auto *raise = new QPushButton(QStringLiteral("+"), level);
    lower->setObjectName(QStringLiteral("triggerLevelDown"));
    raise->setObjectName(QStringLiteral("triggerLevelUp"));
    for (auto *btn : {lower, raise}) {
        btn->setFixedSize(24, 24);
        btn->setAutoRepeat(true);
        btn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E; border-radius:2px; }"
            "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"));
    }
    m_levelSpin = new QDoubleSpinBox(level);
    m_levelSpin->setObjectName(QStringLiteral("triggerLevel"));
    m_levelSpin->setRange(-1000000.0, 1000000.0);
    m_levelSpin->setDecimals(3);
    m_levelSpin->setSingleStep(0.01);
    m_levelSpin->setSuffix(QStringLiteral(" V"));
    m_levelSpin->setAlignment(Qt::AlignRight);
    m_levelSpin->setKeyboardTracking(false);
    m_levelSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_levelSpin->setMinimumHeight(24);
    m_levelSpin->setStyleSheet(QStringLiteral(
        "QDoubleSpinBox#triggerLevel { color:#E8B66D; background:#0D131D; border:1px solid #35475E;"
        " border-radius:2px; padding:2px 5px; font-family:\"Consolas\", monospace; }"
        "QDoubleSpinBox#triggerLevel:focus { border-color:#39A5C8; }"));
    m_halfLevelBtn = new QPushButton(QStringLiteral("50%"), level);
    m_halfLevelBtn->setObjectName(QStringLiteral("triggerHalfLevel"));
    m_halfLevelBtn->setFixedHeight(24);
    m_halfLevelBtn->setToolTip(QStringLiteral("一键将触发电平设为触发通道峰谷中点 (Vmax+Vmin)/2"));
    m_halfLevelBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#E8B66D; border:1px solid #35475E; border-radius:2px; padding:0 7px; font-weight:bold; }"
        "QPushButton:hover:enabled { border-color:#E8B66D; background:#232018; }"));
    connect(lower, &QPushButton::clicked, m_levelSpin, &QDoubleSpinBox::stepDown);
    connect(raise, &QPushButton::clicked, m_levelSpin, &QDoubleSpinBox::stepUp);
    connect(m_halfLevelBtn, &QPushButton::clicked, this, &ParameterPanel::requestHalfTriggerLevel);
    levelLayout->addWidget(lower);
    levelLayout->addWidget(m_levelSpin, 1);
    levelLayout->addWidget(raise);
    levelLayout->addWidget(m_halfLevelBtn);
    inputs->addRow(QStringLiteral("电平"), level);

    form->addRow(m_triggerInputs);
    m_triggerInputs->hide();

    connect(m_srcCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int channel) {
        refreshTriggerDiagram();
        if (!m_updating) emit requestTrigSourceChanged(channel);
    });
    connect(m_levelSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double levelV) {
        refreshTriggerDiagram();
        if (!m_updating) emit requestTrigLevelChanged(levelV);
    });
    auto emitPulse = [this]() {
        refreshTriggerDiagram();
        if (m_updating) return;
        const double mn = m_pulseMinSpin->value();
        const double mx = qMax(mn, m_pulseMaxSpin->value());
        if (mx != m_pulseMaxSpin->value()) {
            const QSignalBlocker block(m_pulseMaxSpin);
            m_pulseMaxSpin->setValue(mx);
        }
        emit requestPulseWidthChanged(mn, mx);
    };
    connect(m_pulseMinSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, emitPulse);
    connect(m_pulseMaxSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, emitPulse);

    m_stateLabel = new QLabel(box);
    m_stateLabel->setAlignment(Qt::AlignCenter);
    form->addRow(QStringLiteral("状态"), m_stateLabel);

    m_forceTrigger = new QPushButton(QStringLiteral("强制触发"), box);
    m_forceTrigger->setObjectName(QStringLiteral("forceTrigger"));
    m_forceTrigger->setMinimumHeight(25);
    m_forceTrigger->setStyleSheet(QStringLiteral(
        "QPushButton#forceTrigger { background:#182230; color:#E8B66D; border:1px solid #594A33; border-radius:2px; font-weight:bold; }"
        "QPushButton#forceTrigger:hover:enabled { border-color:#E8B66D; background:#232018; }"
        "QPushButton#forceTrigger:disabled { background:#101620; color:#5E6D80; border-color:#232F3F; }"));
    m_forceTrigger->hide();
    connect(m_forceTrigger, &QPushButton::clicked, this, &ParameterPanel::requestForceTrigger);
    form->addRow(m_forceTrigger);
    setTrigStateText(QStringLiteral("空闲"));

    m_triggerHint = new QLabel(box);
    m_triggerHint->setObjectName(QStringLiteral("triggerHint"));
    m_triggerHint->setWordWrap(true);
    m_triggerHint->hide();
    form->addRow(m_triggerHint);
    return box;
}

QWidget *ParameterPanel::buildAcqDisplayPane()
{
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMinimumWidth(272);
    scroll->setStyleSheet(QStringLiteral("QScrollArea { background:transparent; }"));

    auto *page = new ResponsiveCardsPage(scroll);

    m_recordStatus = new QLabel(QStringLiteral("状态：等待开始记录\n已存：--  ·  时长：00:00:00"), page);
    m_recordStatus->setObjectName(QStringLiteral("liveRecordStatus"));
    m_recordStatus->setWordWrap(true);
    m_recordStatus->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_recordStatus->setMinimumHeight(48);
    m_recordStatus->setStyleSheet(QStringLiteral(
        "color:#7FE0FF; background:#0F1722; border:1px solid #24384E; border-radius:3px;"
        " padding:5px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:11px;"));
    m_recordStatus->hide();
    page->addHeaderBanner(m_recordStatus);

    // 1. 触发详情
    m_triggerGroup = buildTriggerGroup();
    page->addCard(m_triggerGroup);

    // 2. 采集处理模式
    m_acqBox = new QGroupBox(QStringLiteral("采集处理模式"), page);
    auto *acqForm = new QFormLayout(m_acqBox);
    acqForm->setContentsMargins(8, 8, 8, 8);
    acqForm->setVerticalSpacing(5);

    m_acqProcessCombo = new QComboBox(m_acqBox);
    m_acqProcessCombo->setObjectName(QStringLiteral("acqProcessMode"));
    m_acqProcessCombo->addItems({QStringLiteral("普通采样"),
                                 QStringLiteral("峰值检测"),
                                 QStringLiteral("平均降噪"),
                                 QStringLiteral("高分辨率"),
                                 QStringLiteral("包络模式")});
    acqForm->addRow(QStringLiteral("采集模式"), m_acqProcessCombo);

    m_avgCountRow = new QWidget(m_acqBox);
    auto *avgLayout = new QHBoxLayout(m_avgCountRow);
    avgLayout->setContentsMargins(0, 0, 0, 0);
    m_avgCountCombo = new QComboBox(m_avgCountRow);
    for (int n : {4, 8, 16, 32, 64}) m_avgCountCombo->addItem(QStringLiteral("%1 次").arg(n), n);
    m_avgCountCombo->setCurrentIndex(2);
    avgLayout->addWidget(m_avgCountCombo);
    acqForm->addRow(QStringLiteral("平均次数"), m_avgCountRow);
    m_avgCountLabel = acqForm->labelForField(m_avgCountRow);
    m_avgCountRow->hide();
    if (m_avgCountLabel) m_avgCountLabel->hide();

    m_resetAccumBtn = new QPushButton(QStringLiteral("重置累积"), m_acqBox);
    m_resetAccumBtn->hide();
    acqForm->addRow(m_resetAccumBtn);

    m_autoRollBtn = new QPushButton(QStringLiteral("慢时基自动滚动 (≥ 100 ms/div)"), m_acqBox);
    m_autoRollBtn->setObjectName(QStringLiteral("autoRollButton"));
    m_autoRollBtn->setCheckable(true);
    m_autoRollBtn->setStyleSheet(industrialToggleStyle());
    m_autoRollBtn->setToolTip(QStringLiteral("默认关闭（大于 1 s 时仍保持定长触发采集）；开启后当时基 ≥ 100 ms/div 自动切换连续滚动模式"));
    acqForm->addRow(m_autoRollBtn);
    page->addCard(m_acqBox);

    connect(m_acqProcessCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        const auto m = static_cast<AcqProcessMode>(qBound(0, idx, 4));
        m_avgCountRow->setVisible(m == AcqProcessMode::Average);
        if (m_avgCountLabel) m_avgCountLabel->setVisible(m == AcqProcessMode::Average);
        m_resetAccumBtn->setVisible(m == AcqProcessMode::Average || m == AcqProcessMode::Envelope);
        if (!m_updating) emit acqProcessModeChanged(m);
    });
    connect(m_avgCountCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (!m_updating && idx >= 0) emit averageCountChanged(m_avgCountCombo->itemData(idx).toInt());
    });
    connect(m_resetAccumBtn, &QPushButton::clicked, this, &ParameterPanel::resetAccumulationRequested);
    connect(m_autoRollBtn, &QPushButton::toggled, this, [this](bool on) {
        if (!m_updating) emit autoRollToggled(on);
    });

    // 2b. 时基、水平位移与垂直刻度（示波 / 存储 / 回放通用，支持共轴与叠加精准键入）
    m_axisScaleBox = new QGroupBox(QStringLiteral("时基与垂直刻度"), page);
    m_axisScaleBox->setObjectName(QStringLiteral("paramAxisScaleBox"));
    auto *axisForm = new QFormLayout(m_axisScaleBox);
    axisForm->setContentsMargins(7, 8, 7, 8);
    axisForm->setHorizontalSpacing(5);
    axisForm->setVerticalSpacing(5);

    const QString axisStepCss = QStringLiteral(
        "QPushButton { background:#132032; color:#CFE4F7; border:1px solid #2C4561;"
        " border-radius:3px; padding:0px; font-size:12px; font-weight:bold; min-width:20px; max-width:20px; min-height:22px; max-height:22px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#FFFFFF; background:#1A324B; }");
    const QString axisZeroCss = QStringLiteral(
        "QPushButton { background:#132032; color:#F5C970; border:1px solid #4A3D28;"
        " border-radius:3px; padding:0px 5px; font-size:11px; font-weight:bold; min-width:34px; max-width:38px; min-height:22px; max-height:22px; }"
        "QPushButton:hover { border-color:#F59E0B; background:#231D14; color:#FDE68A; }");
    const QString compactUnitComboCss = QStringLiteral(
        "QComboBox { combobox-popup:0; padding:1px 14px 1px 4px; min-height:22px; max-height:22px; font-size:11px; }"
        "QComboBox::drop-down { width:14px; }");

    auto *ahRow = new QHBoxLayout;
    ahRow->setContentsMargins(0, 0, 0, 0);
    ahRow->setSpacing(3);
    auto *ahMinus = new QPushButton(QStringLiteral("−"), m_axisScaleBox);
    ahMinus->setStyleSheet(axisStepCss);
    ahMinus->setCursor(Qt::PointingHandCursor);
    m_axisHDivSpin = new QDoubleSpinBox(m_axisScaleBox);
    m_axisHDivSpin->setObjectName(QStringLiteral("paramAxisTimeBaseSpin"));
    m_axisHDivSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_axisHDivSpin->setRange(0.001, 1000000.0);
    m_axisHDivSpin->setDecimals(3);
    m_axisHDivSpin->setMinimumWidth(52);
    m_axisHDivSpin->setAlignment(Qt::AlignRight);
    m_axisHDivSpin->setKeyboardTracking(false);
    m_axisHDivUnit = new QComboBox(m_axisScaleBox);
    m_axisHDivUnit->setObjectName(QStringLiteral("paramAxisTimeBaseUnit"));
    m_axisHDivUnit->addItems({QStringLiteral("ns"), QStringLiteral("µs"),
                              QStringLiteral("ms"), QStringLiteral("s")});
    m_axisHDivUnit->setCurrentIndex(2);
    m_axisHDivUnit->setFixedWidth(54);
    m_axisHDivUnit->setStyleSheet(compactUnitComboCss);
    auto *ahPlus = new QPushButton(QStringLiteral("+"), m_axisScaleBox);
    ahPlus->setStyleSheet(axisStepCss);
    ahPlus->setCursor(Qt::PointingHandCursor);
    ahRow->addWidget(ahMinus);
    ahRow->addWidget(m_axisHDivSpin, 1);
    ahRow->addWidget(m_axisHDivUnit);
    ahRow->addWidget(ahPlus);
    axisForm->addRow(QStringLiteral("时基/div"), ahRow);

    auto *apRow = new QHBoxLayout;
    apRow->setContentsMargins(0, 0, 0, 0);
    apRow->setSpacing(3);
    m_axisHPosSpin = new QDoubleSpinBox(m_axisScaleBox);
    m_axisHPosSpin->setObjectName(QStringLiteral("paramAxisHPosSpin"));
    m_axisHPosSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_axisHPosSpin->setRange(-1000000.0, 1000000.0);
    m_axisHPosSpin->setDecimals(3);
    m_axisHPosSpin->setMinimumWidth(56);
    m_axisHPosSpin->setAlignment(Qt::AlignRight);
    m_axisHPosSpin->setKeyboardTracking(false);
    m_axisHPosUnit = new QComboBox(m_axisScaleBox);
    m_axisHPosUnit->setObjectName(QStringLiteral("paramAxisHPosUnit"));
    m_axisHPosUnit->addItems({QStringLiteral("ns"), QStringLiteral("µs"),
                              QStringLiteral("ms"), QStringLiteral("s")});
    m_axisHPosUnit->setCurrentIndex(2);
    m_axisHPosUnit->setFixedWidth(54);
    m_axisHPosUnit->setStyleSheet(compactUnitComboCss);
    auto *apZero = new QPushButton(QStringLiteral("归零"), m_axisScaleBox);
    apZero->setStyleSheet(axisZeroCss);
    apZero->setCursor(Qt::PointingHandCursor);
    apRow->addWidget(m_axisHPosSpin, 1);
    apRow->addWidget(m_axisHPosUnit);
    apRow->addWidget(apZero);
    axisForm->addRow(QStringLiteral("水平位移"), apRow);

    m_axisVModeLbl = new QLabel(QStringLiteral("叠加垂直 · 焦点 CH0"), m_axisScaleBox);
    m_axisVModeLbl->setStyleSheet(QStringLiteral("color:#7DD3FC; font-size:11px; font-weight:bold; background:transparent;"));
    axisForm->addRow(m_axisVModeLbl);

    auto *avRow = new QHBoxLayout;
    avRow->setContentsMargins(0, 0, 0, 0);
    avRow->setSpacing(3);
    auto *avMinus = new QPushButton(QStringLiteral("−"), m_axisScaleBox);
    avMinus->setStyleSheet(axisStepCss);
    avMinus->setCursor(Qt::PointingHandCursor);
    m_axisVDivSpin = new QDoubleSpinBox(m_axisScaleBox);
    m_axisVDivSpin->setObjectName(QStringLiteral("paramAxisVoltDivSpin"));
    m_axisVDivSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_axisVDivSpin->setRange(0.001, 1000000.0);
    m_axisVDivSpin->setDecimals(3);
    m_axisVDivSpin->setMinimumWidth(64);
    m_axisVDivSpin->setSuffix(QStringLiteral(" V/div"));
    m_axisVDivSpin->setAlignment(Qt::AlignRight);
    m_axisVDivSpin->setKeyboardTracking(false);
    auto *avPlus = new QPushButton(QStringLiteral("+"), m_axisScaleBox);
    avPlus->setStyleSheet(axisStepCss);
    avPlus->setCursor(Qt::PointingHandCursor);
    avRow->addWidget(avMinus);
    avRow->addWidget(m_axisVDivSpin, 1);
    avRow->addWidget(avPlus);
    axisForm->addRow(QStringLiteral("垂直档位"), avRow);

    auto *aoRow = new QHBoxLayout;
    aoRow->setContentsMargins(0, 0, 0, 0);
    aoRow->setSpacing(3);
    m_axisVOffSpin = new QDoubleSpinBox(m_axisScaleBox);
    m_axisVOffSpin->setObjectName(QStringLiteral("paramAxisVOffSpin"));
    m_axisVOffSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_axisVOffSpin->setRange(-1000000.0, 1000000.0);
    m_axisVOffSpin->setDecimals(3);
    m_axisVOffSpin->setMinimumWidth(64);
    m_axisVOffSpin->setSuffix(QStringLiteral(" V"));
    m_axisVOffSpin->setAlignment(Qt::AlignRight);
    m_axisVOffSpin->setKeyboardTracking(false);
    auto *aoZero = new QPushButton(QStringLiteral("归零"), m_axisScaleBox);
    aoZero->setStyleSheet(axisZeroCss);
    aoZero->setCursor(Qt::PointingHandCursor);
    aoRow->addWidget(m_axisVOffSpin, 1);
    aoRow->addWidget(aoZero);
    axisForm->addRow(QStringLiteral("垂直偏置"), aoRow);
    page->addCard(m_axisScaleBox);

    auto emitAxisHDiv = [this]() {
        if (m_updating) return;
        const double ms = qBound(0.00001,
            m_axisHDivSpin->value() * AxisScaleFlyoutPopup::unitMultiplierMs(m_axisHDivUnit->currentIndex()),
            1000000.0);
        m_axisTimeScaleMs = ms;
        emit axisTimeBaseChanged(ms);
    };
    auto emitAxisHPos = [this]() {
        if (m_updating) return;
        const double ms = m_axisHPosSpin->value() * AxisScaleFlyoutPopup::unitMultiplierMs(m_axisHPosUnit->currentIndex());
        m_axisHPosMs = ms;
        emit axisHorizontalOffsetChanged(ms);
    };
    connect(ahMinus, &QPushButton::clicked, this, [this]() {
        const double next = AxisScaleFlyoutPopup::stepOneTwoFive(m_axisTimeScaleMs, -1, 0.00001, 1000000.0);
        m_axisTimeScaleMs = next;
        emit axisTimeBaseChanged(next);
    });
    connect(ahPlus, &QPushButton::clicked, this, [this]() {
        const double next = AxisScaleFlyoutPopup::stepOneTwoFive(m_axisTimeScaleMs, +1, 0.00001, 1000000.0);
        m_axisTimeScaleMs = next;
        emit axisTimeBaseChanged(next);
    });
    connect(m_axisHDivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [emitAxisHDiv](double) { emitAxisHDiv(); });
    connect(m_axisHDivUnit, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [emitAxisHDiv](int) { emitAxisHDiv(); });

    connect(apZero, &QPushButton::clicked, this, [this]() {
        m_axisHPosMs = 0.0;
        emit axisResetT0Requested();
    });
    connect(m_axisHPosSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [emitAxisHPos](double) { emitAxisHPos(); });
    connect(m_axisHPosUnit, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [emitAxisHPos](int) { emitAxisHPos(); });

    connect(avMinus, &QPushButton::clicked, this, [this]() {
        const double next = AxisScaleFlyoutPopup::stepOneTwoFive(m_axisVPerDiv, -1, 0.001, 1000000.0);
        m_axisVPerDiv = next;
        emit axisVerticalScaleChanged(next);
    });
    connect(avPlus, &QPushButton::clicked, this, [this]() {
        const double next = AxisScaleFlyoutPopup::stepOneTwoFive(m_axisVPerDiv, +1, 0.001, 1000000.0);
        m_axisVPerDiv = next;
        emit axisVerticalScaleChanged(next);
    });
    connect(m_axisVDivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_updating) {
            m_axisVPerDiv = v;
            emit axisVerticalScaleChanged(v);
        }
    });
    connect(m_axisVOffSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_updating) emit axisVerticalOffsetChanged(v);
    });
    connect(aoZero, &QPushButton::clicked, this, [this]() {
        m_axisVOffSpin->setValue(0.0);
    });

    // 3. 显示与余晖
    auto *dispBox = new QGroupBox(QStringLiteral("波形显示与坐标系"), page);
    auto *dispForm = new QFormLayout(dispBox);
    dispForm->setContentsMargins(8, 8, 8, 8);
    dispForm->setVerticalSpacing(5);

    auto *renderWrap = new QWidget(dispBox);
    auto *renderLay = new QHBoxLayout(renderWrap);
    renderLay->setContentsMargins(0, 0, 0, 0);
    renderLay->setSpacing(0);
    auto *renderGroup = new QButtonGroup(renderWrap);
    static const char *kRenderLabels[] = {"折线", "正弦", "采样点"};
    for (int i = 0; i < 3; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kRenderLabels[i]), renderWrap);
        btn->setObjectName(QStringLiteral("traceRenderBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segStyle(size_t(i), 3));
        renderGroup->addButton(btn, i);
        renderLay->addWidget(btn, 1);
        m_renderModeBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (!m_updating) emit traceRenderModeChanged(static_cast<TraceRenderMode>(i));
        });
    }
    m_renderModeBtns[0]->setChecked(true);
    dispForm->addRow(QStringLiteral("绘制方式"), renderWrap);

    auto *persRow = new QWidget(dispBox);
    auto *persLayout = new QHBoxLayout(persRow);
    persLayout->setContentsMargins(0, 0, 0, 0);
    persLayout->setSpacing(4);
    m_persistCombo = new QComboBox(persRow);
    m_persistCombo->addItem(QStringLiteral("关闭"), 0);
    m_persistCombo->addItem(QStringLiteral("0.5 s"), 500);
    m_persistCombo->addItem(QStringLiteral("2.0 s"), 2000);
    m_persistCombo->addItem(QStringLiteral("5.0 s"), 5000);
    m_persistCombo->addItem(QStringLiteral("无限余晖"), -1);
    m_clearPersistBtn = new QPushButton(QStringLiteral("清除"), persRow);
    m_clearPersistBtn->hide();
    persLayout->addWidget(m_persistCombo, 1);
    persLayout->addWidget(m_clearPersistBtn);
    dispForm->addRow(QStringLiteral("波形余晖"), persRow);
    m_persistRowWidget = persRow;
    m_persistRowLabel = dispForm->labelForField(persRow);

    auto *coordWrap = new QWidget(dispBox);
    auto *coordLay = new QHBoxLayout(coordWrap);
    coordLay->setContentsMargins(0, 0, 0, 0);
    coordLay->setSpacing(0);
    auto *coordGroup = new QButtonGroup(coordWrap);
    static const char *kCoordLabels[] = {"YT 时域", "XY 李萨如"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kCoordLabels[i]), coordWrap);
        btn->setObjectName(QStringLiteral("coordModeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(segStyle(size_t(i), 2));
        coordGroup->addButton(btn, i);
        coordLay->addWidget(btn, 1);
        m_coordModeBtns[i] = btn;
    }
    m_coordModeBtns[0]->setChecked(true);
    dispForm->addRow(QStringLiteral("坐标系"), coordWrap);

    m_xySourceRow = new QWidget(dispBox);
    auto *xyLayout = new QHBoxLayout(m_xySourceRow);
    xyLayout->setContentsMargins(0, 0, 0, 0);
    xyLayout->setSpacing(4);
    m_xyChXCombo = new QComboBox(m_xySourceRow);
    m_xyChYCombo = new QComboBox(m_xySourceRow);
    populate32Channels(m_xyChXCombo);
    populate32Channels(m_xyChYCombo);
    m_xyChYCombo->setCurrentIndex(1);
    xyLayout->addWidget(new QLabel(QStringLiteral("X:"), m_xySourceRow));
    xyLayout->addWidget(m_xyChXCombo, 1);
    xyLayout->addWidget(new QLabel(QStringLiteral("Y:"), m_xySourceRow));
    xyLayout->addWidget(m_xyChYCombo, 1);
    dispForm->addRow(QStringLiteral("XY 源"), m_xySourceRow);
    m_xySourceLabel = dispForm->labelForField(m_xySourceRow);
    m_xySourceRow->hide();
    if (m_xySourceLabel) m_xySourceLabel->hide();
    page->addCard(dispBox);

    connect(m_persistCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        const int ms = m_persistCombo->itemData(idx).toInt();
        m_clearPersistBtn->setVisible(ms != 0);
        if (!m_updating) emit persistenceChanged(ms);
    });
    connect(m_clearPersistBtn, &QPushButton::clicked, this, &ParameterPanel::clearPersistenceRequested);
    auto emitXy = [this]() {
        const bool xy = m_coordModeBtns[1]->isChecked();
        m_xySourceRow->setVisible(xy);
        if (m_xySourceLabel) m_xySourceLabel->setVisible(xy);
        if (!m_updating) emit xyModeChanged(xy, m_xyChXCombo->currentIndex(), m_xyChYCombo->currentIndex());
    };
    connect(m_coordModeBtns[0], &QPushButton::clicked, this, emitXy);
    connect(m_coordModeBtns[1], &QPushButton::clicked, this, emitXy);
    connect(m_xyChXCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, emitXy);
    connect(m_xyChYCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, emitXy);

    scroll->setWidget(page);
    return scroll;
}

QWidget *ParameterPanel::buildMathPane()
{
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMinimumWidth(272);
    scroll->setStyleSheet(QStringLiteral("QScrollArea { background:transparent; }"));

    auto *page = new ResponsiveCardsPage(scroll);

    m_recordMathHint = new QLabel(QStringLiteral("设备记录回放暂不支持数学运算和参考波形。"), page);
    m_recordMathHint->setWordWrap(true);
    page->addCard(m_recordMathHint);

    // 1. Math 数学运算
    m_mathGroup = new QGroupBox(QStringLiteral("数学运算 (M1)"), page);
    auto *mathLayout = new QVBoxLayout(m_mathGroup);
    mathLayout->setContentsMargins(8, 6, 8, 6);
    mathLayout->setSpacing(4);
    m_mathBox = new QWidget(m_mathGroup);
    m_mathBox->setObjectName(QStringLiteral("mathConfigBox"));
    auto *mathForm = new QFormLayout(m_mathBox);
    mathForm->setContentsMargins(4, 2, 0, 0);
    mathForm->setVerticalSpacing(4);
    m_mathOpCombo = new QComboBox(m_mathBox);
    m_mathOpCombo->addItems({QStringLiteral("A − B (差分)"), QStringLiteral("A + B (求和)"),
                             QStringLiteral("A × B (瞬时功率)"), QStringLiteral("dA/dt (微分)"),
                             QStringLiteral("∫A dt (积分)"), QStringLiteral("低通平滑")});
    m_mathSrcACombo = new QComboBox(m_mathBox);
    populate32Channels(m_mathSrcACombo);
    m_mathSrcBRow = new QWidget(m_mathBox);
    auto *sbLay = new QHBoxLayout(m_mathSrcBRow);
    sbLay->setContentsMargins(0, 0, 0, 0);
    m_mathSrcBCombo = new QComboBox(m_mathSrcBRow);
    populate32Channels(m_mathSrcBCombo);
    m_mathSrcBCombo->setCurrentIndex(1);
    sbLay->addWidget(m_mathSrcBCombo);
    m_mathScaleSpin = new KnobStepSpinBox(m_mathBox);
    m_mathScaleSpin->setRange(0.001, 10000.0);
    m_mathScaleSpin->setDecimals(3);
    m_mathScaleSpin->setValue(1.0);
    m_mathOffsetSpin = new QDoubleSpinBox(m_mathBox);
    m_mathOffsetSpin->setRange(-10000.0, 10000.0);
    m_mathOffsetSpin->setDecimals(3);
    mathForm->addRow(QStringLiteral("运算"), m_mathOpCombo);
    mathForm->addRow(QStringLiteral("源 A"), m_mathSrcACombo);
    mathForm->addRow(QStringLiteral("源 B"), m_mathSrcBRow);
    m_mathSrcBLabel = mathForm->labelForField(m_mathSrcBRow);
    mathForm->addRow(QStringLiteral("M1 垂直档位"), m_mathScaleSpin);
    mathForm->addRow(QStringLiteral("M1 垂直位移"), m_mathOffsetSpin);
    mathLayout->addWidget(m_mathBox);
    page->addCard(m_mathGroup);

    for (QComboBox *cb : {m_mathOpCombo, m_mathSrcACombo, m_mathSrcBCombo})
        connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
            const int op = m_mathOpCombo->currentIndex();
            m_mathSrcBRow->setVisible(op <= 2);
            if (m_mathSrcBLabel) m_mathSrcBLabel->setVisible(op <= 2);
            if (!m_updating) emitMathConfig();
        });
    for (QDoubleSpinBox *sp : {m_mathScaleSpin, m_mathOffsetSpin})
        connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
            if (!m_updating) emitMathConfig();
        });

    // 3. REF 参考波形
    m_refGroup = new QGroupBox(QStringLiteral("参考波形"), page);
    auto *refGrid = new QGridLayout(m_refGroup);
    refGrid->setContentsMargins(8, 6, 8, 6);
    refGrid->setSpacing(4);
    for (int slot = 0; slot < 2; ++slot) {
        auto &r = m_refRows[slot];
        r.status = new QLabel(QStringLiteral("R%1: 空").arg(slot + 1), m_refGroup);
        r.freeze = new QPushButton(QStringLiteral("冻结"), m_refGroup);
        r.toggleVis = new QPushButton(QStringLiteral("显示"), m_refGroup);
        r.clear = new QPushButton(QStringLiteral("清除"), m_refGroup);
        r.toggleVis->setCheckable(true);
        r.toggleVis->setEnabled(false);
        r.clear->setEnabled(false);
        for (auto *b : {r.freeze, r.toggleVis, r.clear}) {
            b->setStyleSheet(QStringLiteral(
                "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E; border-radius:2px; padding:2px 6px; }"
                "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
                "QPushButton:checked { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }"
                "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }"));
        }
        refGrid->addWidget(r.status, slot, 0);
        refGrid->addWidget(r.freeze, slot, 1);
        refGrid->addWidget(r.toggleVis, slot, 2);
        refGrid->addWidget(r.clear, slot, 3);
        connect(r.freeze, &QPushButton::clicked, this, [this, slot]() { emit refCaptureRequested(slot); });
        connect(r.toggleVis, &QPushButton::toggled, this, [this, slot](bool on) {
            if (!m_updating) emit refVisibleToggled(slot, on);
        });
        connect(r.clear, &QPushButton::clicked, this, [this, slot]() { emit refClearRequested(slot); });
    }
    page->addCard(m_refGroup);

    scroll->setWidget(page);
    return scroll;
}

void ParameterPanel::buildFftControls()
{
    m_fftGroup = new QGroupBox(this);
    m_fftGroup->setObjectName(QStringLiteral("fftCompactToolbarGroup"));
    m_fftGroup->setStyleSheet(QStringLiteral(
        "QGroupBox#fftCompactToolbarGroup {"
        "  background:#0E1520; border:1px solid #1E2E42; border-radius:6px; margin-top:0px; padding:0px;"
        "}"
        "QGroupBox#fftCompactToolbarGroup QComboBox,"
        "QGroupBox#fftCompactToolbarGroup QDoubleSpinBox {"
        "  min-height:19px; max-height:19px; padding:2px 6px;"
        "}"
        "QGroupBox#fftCompactToolbarGroup QPushButton {"
        "  min-height:19px; max-height:19px; padding:2px 10px;"
        "}"));
    auto *fftLayout = new QVBoxLayout(m_fftGroup);
    fftLayout->setContentsMargins(8, 6, 8, 6);
    fftLayout->setSpacing(5);

    auto *fftBox = new ResponsiveFftControlsBox(m_fftGroup);
    m_fftBox = fftBox;

    auto makeLbl = [fftBox](const QString &t) {
        auto *l = new QLabel(t, fftBox);
        l->setStyleSheet(QStringLiteral("color:#8A9FB5; font-size:11px; background:transparent;"));
        l->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        return l;
    };

    auto configureCombo = [](QComboBox *cb) {
        cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        cb->setMinimumContentsLength(4);
        cb->setMinimumWidth(0);
        cb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        if (cb->view()) cb->view()->setTextElideMode(Qt::ElideNone);
    };

    m_fftSrcCombo = new QComboBox(fftBox);
    populate32Channels(m_fftSrcCombo);
    configureCombo(m_fftSrcCombo);

    m_fftWindowCombo = new QComboBox(fftBox);
    m_fftWindowCombo->addItems({QStringLiteral("汉宁窗"), QStringLiteral("海明窗"),
                                QStringLiteral("布莱克曼窗"), QStringLiteral("平顶窗"),
                                QStringLiteral("矩形窗")});
    configureCombo(m_fftWindowCombo);

    m_fftUnitCombo = new QComboBox(fftBox);
    m_fftUnitCombo->addItems({QStringLiteral("dBV 对数"), QStringLiteral("Vrms 线性")});
    configureCombo(m_fftUnitCombo);

    m_fftPointsCombo = new QComboBox(fftBox);
    m_fftPointsCombo->setObjectName(QStringLiteral("fftSamplePoints"));
    m_fftPointsCombo->addItem(QStringLiteral("自动 (≤16K)"), 0);
    for (int points = 1024; points <= FftConfig::MaxSamplePoints; points *= 2)
        m_fftPointsCombo->addItem(locale().toString(points), points);
    configureCombo(m_fftPointsCombo);
    m_fftPointsCombo->setToolTip(QStringLiteral("FFT 使用选定数量的连续样点，数据不足时等待更多样点"));

    auto makeFrequencyInput = [fftBox]() {
        auto *input = new CompactFreqSpinBox(fftBox);
        input->setDecimals(2);
        input->setRange(0.0, 1.0e9);
        input->setSingleStep(100.0);
        input->setSuffix(QStringLiteral(" Hz"));
        input->setKeyboardTracking(false);
        input->setMinimumWidth(0);
        input->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        return input;
    };
    m_fftStartHz = makeFrequencyInput();
    m_fftStartHz->setObjectName(QStringLiteral("fftStartHz"));
    m_fftStopHz = makeFrequencyInput();
    m_fftStopHz->setObjectName(QStringLiteral("fftStopHz"));
    m_fftStopHz->setSpecialValueText(QStringLiteral("自动 (fs/2)"));
    for (auto *input : {m_fftStartHz, m_fftStopHz}) {
        connect(input, &QDoubleSpinBox::editingFinished, this, [this, input]() {
            if (m_updating) return;
            if (m_fftStopHz->value() > 0.0 && m_fftStopHz->value() <= m_fftStartHz->value()) {
                (input == m_fftStartHz ? m_fftStopHz : m_fftStartHz)->setValue(0.0);
            }
            emitFftConfig();
        });
    }
    auto *fullRange = new QPushButton(QStringLiteral("全频段"), fftBox);
    fullRange->setObjectName(QStringLiteral("fftFullRangeBtn"));
    fullRange->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(fullRange, &QPushButton::clicked, this, [this]() {
        m_fftStartHz->setValue(0.0);
        m_fftStopHz->setValue(0.0);
        emitFftConfig();
    });

    ResponsiveFftControlsBox::Widgets w;
    w.lblSrc = makeLbl(QStringLiteral("通道"));
    w.lblWin = makeLbl(QStringLiteral("窗函数"));
    w.lblUnit = makeLbl(QStringLiteral("垂直刻度"));
    w.lblPts = makeLbl(QStringLiteral("FFT 点数"));
    w.lblStart = makeLbl(QStringLiteral("起始频率"));
    w.lblStop = makeLbl(QStringLiteral("截止频率"));
    w.src = m_fftSrcCombo;
    w.win = m_fftWindowCombo;
    w.unit = m_fftUnitCombo;
    w.pts = m_fftPointsCombo;
    w.startHz = m_fftStartHz;
    w.stopHz = m_fftStopHz;
    w.fullRange = fullRange;
    fftBox->setWidgets(w);

    fftLayout->addWidget(fftBox);

    for (QComboBox *cb : {m_fftSrcCombo, m_fftWindowCombo, m_fftUnitCombo, m_fftPointsCombo})
        connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
            if (!m_updating) emitFftConfig();
        });
}

QGroupBox *ParameterPanel::buildCursorGroup()
{
    auto *box = new QGroupBox(QStringLiteral("多组光标与跟踪"), this);
    auto *layout = new QVBoxLayout(box);
    layout->setContentsMargins(8, 6, 8, 8);
    layout->setSpacing(6);

    auto *groupRow = new QHBoxLayout;
    groupRow->setSpacing(3);
    const QString compactBtnStyle = QStringLiteral(
        "QPushButton { background:#141C28; color:#9EB2C7; border:1px solid #35475E;"
        " border-radius:2px; padding:2px 6px; min-height:20px; }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:checked { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }");
    for (int i = 0; i < kMaxCursorGroups; ++i) {
        const auto pairCols = cursorGroupColors(i + 1);
        auto *gb = new QPushButton(QStringLiteral("G%1").arg(i + 1), box);
        gb->setObjectName(QStringLiteral("cursorGroupBtn%1").arg(i + 1));
        gb->setCheckable(true);
        gb->setMinimumWidth(30);
        gb->setStyleSheet(QStringLiteral(
            "QPushButton { background:#141C28; color:#9EB2C7; border:1px solid #35475E;"
            " border-bottom:2px solid %1; border-radius:2px; padding:2px 6px; min-height:20px; }"
            "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
            "QPushButton:checked { background:#1B455F; border-color:%1; color:#EAF6FC; font-weight:bold; }")
            .arg(pairCols.first.name()));
        connect(gb, &QPushButton::clicked, this, [this, i]() {
            if (!m_updating) emit cursorGroupSelected(i);
        });
        m_cursorGroupBtns[i] = gb;
        groupRow->addWidget(gb);
        if (i > 0) gb->hide();
    }
    m_cursorAddBtn = new QPushButton(QStringLiteral("+"), box);
    m_cursorAddBtn->setObjectName(QStringLiteral("cursorAddBtn"));
    m_cursorAddBtn->setToolTip(QStringLiteral("新增一组光标（最多 4 组）"));
    m_cursorAddBtn->setFixedWidth(26);
    m_cursorAddBtn->setStyleSheet(compactBtnStyle);
    connect(m_cursorAddBtn, &QPushButton::clicked, this, [this]() { emit cursorGroupAddRequested(); });

    m_cursorRemoveBtn = new QPushButton(QStringLiteral("×"), box);
    m_cursorRemoveBtn->setObjectName(QStringLiteral("cursorRemoveBtn"));
    m_cursorRemoveBtn->setToolTip(QStringLiteral("删除当前光标组（至少保留 G1）"));
    m_cursorRemoveBtn->setFixedWidth(26);
    m_cursorRemoveBtn->setStyleSheet(compactBtnStyle);
    m_cursorRemoveBtn->setEnabled(false);
    connect(m_cursorRemoveBtn, &QPushButton::clicked, this, [this]() {
        const int idx = m_bound ? m_bound->activeCursorGroupIndex() : 0;
        emit cursorGroupRemoveRequested(idx);
    });

    m_cursorCardBtn = new QPushButton(QStringLiteral("浮卡"), box);
    m_cursorCardBtn->setObjectName(QStringLiteral("cursorCardBtn"));
    m_cursorCardBtn->setCheckable(true);
    m_cursorCardBtn->setChecked(true);
    m_cursorCardBtn->setToolTip(QStringLiteral("显示/隐藏画布可拖动光标读数卡片"));
    m_cursorCardBtn->setStyleSheet(compactBtnStyle);
    connect(m_cursorCardBtn, &QPushButton::toggled, this, [this](bool checked) {
        if (!m_updating) emit cursorReadoutCardToggled(checked);
    });

    groupRow->addWidget(m_cursorAddBtn);
    groupRow->addWidget(m_cursorRemoveBtn);
    groupRow->addStretch(1);
    groupRow->addWidget(m_cursorCardBtn);
    layout->addLayout(groupRow);

    auto *selector = new QHBoxLayout;
    selector->setSpacing(0);
    auto *group = new QButtonGroup(box);
    const QStringList labels = {QStringLiteral("关"), QStringLiteral("X"),
                                QStringLiteral("Y"), QStringLiteral("XY"), QStringLiteral("跟踪")};
    for (int mode = 0; mode < labels.size(); ++mode) {
        auto *button = new QPushButton(labels[mode], box);
        button->setObjectName(QStringLiteral("cursorMode%1").arg(mode));
        button->setCheckable(true);
        button->setStyleSheet(segStyle(size_t(mode), size_t(labels.size())));
        group->addButton(button, mode);
        m_cursorModeButtons[mode] = button;
        selector->addWidget(button, 1);
        connect(button, &QPushButton::clicked, this, [this, mode]() { emit requestCursorMode(mode); });
    }
    layout->addLayout(selector);

    m_cursorCtrlRow = new QWidget(box);
    auto *ctrlLay = new QHBoxLayout(m_cursorCtrlRow);
    ctrlLay->setContentsMargins(0, 0, 0, 0);
    ctrlLay->setSpacing(4);
    auto *anchorGrp = new QButtonGroup(m_cursorCtrlRow);
    const QStringList anchorLabels = {QStringLiteral("锁波形"), QStringLiteral("锁屏幕")};
    for (int a = 0; a < 2; ++a) {
        auto *ab = new QPushButton(anchorLabels[a], m_cursorCtrlRow);
        ab->setObjectName(QStringLiteral("cursorAnchorBtn%1").arg(a));
        ab->setCheckable(true);
        ab->setStyleSheet(segStyle(size_t(a), 2));
        anchorGrp->addButton(ab, a);
        m_cursorAnchorBtns[a] = ab;
        ctrlLay->addWidget(ab, 1);
        connect(ab, &QPushButton::clicked, this, [this, a]() {
            if (!m_updating) emit cursorAnchorChanged(static_cast<CursorAnchor>(a));
        });
    }
    m_cursorAnchorBtns[0]->setChecked(true);

    m_cursorLinkBtn = new QPushButton(QStringLiteral("联动"), m_cursorCtrlRow);
    m_cursorLinkBtn->setObjectName(QStringLiteral("cursorLinkBtn"));
    m_cursorLinkBtn->setCheckable(true);
    m_cursorLinkBtn->setToolTip(QStringLiteral("锁定 A/B 间距同步拖动（画布上按住 Alt 亦可临时联动）"));
    m_cursorLinkBtn->setStyleSheet(compactBtnStyle);
    connect(m_cursorLinkBtn, &QPushButton::toggled, this, [this](bool on) {
        if (!m_updating) {
            const int idx = m_bound ? m_bound->activeCursorGroupIndex() : 0;
            emit cursorLinkChanged(idx, on);
        }
    });

    m_cursorPullBtn = new QPushButton(QStringLiteral("拉回"), m_cursorCtrlRow);
    m_cursorPullBtn->setObjectName(QStringLiteral("cursorPullBtn"));
    m_cursorPullBtn->setToolTip(QStringLiteral("将当前组光标拉回当前可见视窗默认位置"));
    m_cursorPullBtn->setStyleSheet(compactBtnStyle);
    connect(m_cursorPullBtn, &QPushButton::clicked, this, [this]() { emit cursorPullToViewRequested(); });

    ctrlLay->addWidget(m_cursorLinkBtn);
    ctrlLay->addWidget(m_cursorPullBtn);
    m_cursorCtrlRow->hide();
    layout->addWidget(m_cursorCtrlRow);

    m_cursorSourceArea = new QWidget(box);
    auto *srcAreaLay = new QVBoxLayout(m_cursorSourceArea);
    srcAreaLay->setContentsMargins(0, 0, 0, 0);
    srcAreaLay->setSpacing(4);

    m_xySourceInfoLabel = new QLabel(QStringLiteral("XY 参考源：CH0 / CH1"), m_cursorSourceArea);
    m_xySourceInfoLabel->setStyleSheet(QStringLiteral(
        "color:#79D0EE; background:#0F1722; border:1px solid #1E2B3D; border-radius:2px; padding:3px 6px;"));
    m_xySourceInfoLabel->hide();
    srcAreaLay->addWidget(m_xySourceInfoLabel);

    m_trackSourceRow = new QWidget(m_cursorSourceArea);
    auto *trLayout = new QHBoxLayout(m_trackSourceRow);
    trLayout->setContentsMargins(0, 0, 0, 0);
    trLayout->setSpacing(4);
    m_cursorSrcALabel = new QLabel(QStringLiteral("A 源"), m_trackSourceRow);
    m_trackChCombo = new QComboBox(m_trackSourceRow);
    m_trackChCombo->setObjectName(QStringLiteral("cursorSourceACombo"));
    populate32Channels(m_trackChCombo);
    for (int i = 0; i < 32; ++i) m_trackChCombo->setItemData(i, i);
    m_cursorSameSrcCheck = new QCheckBox(QStringLiteral("同源"), m_trackSourceRow);
    m_cursorSameSrcCheck->setChecked(true);
    trLayout->addWidget(m_cursorSrcALabel);
    trLayout->addWidget(m_trackChCombo, 1);
    trLayout->addWidget(m_cursorSameSrcCheck);
    m_trackSourceRow->hide();
    srcAreaLay->addWidget(m_trackSourceRow);

    m_cursorSrcBRow = new QWidget(m_cursorSourceArea);
    auto *bLayout = new QHBoxLayout(m_cursorSrcBRow);
    bLayout->setContentsMargins(0, 0, 0, 0);
    bLayout->setSpacing(4);
    bLayout->addWidget(new QLabel(QStringLiteral("B 源"), m_cursorSrcBRow));
    m_cursorSrcBCombo = new QComboBox(m_cursorSrcBRow);
    m_cursorSrcBCombo->setObjectName(QStringLiteral("cursorSourceBCombo"));
    populate32Channels(m_cursorSrcBCombo);
    for (int i = 0; i < 32; ++i) m_cursorSrcBCombo->setItemData(i, i);
    bLayout->addWidget(m_cursorSrcBCombo, 1);
    m_cursorSrcBRow->hide();
    srcAreaLay->addWidget(m_cursorSrcBRow);

    m_trackAllVisibleCheck = new QCheckBox(QStringLiteral("全可见通道探针"), m_cursorSourceArea);
    m_trackAllVisibleCheck->setObjectName(QStringLiteral("trackAllVisibleCheck"));
    m_trackAllVisibleCheck->hide();
    srcAreaLay->addWidget(m_trackAllVisibleCheck);

    layout->addWidget(m_cursorSourceArea);

    auto emitSourceChange = [this]() {
        if (m_updating) return;
        const int idx = m_bound ? m_bound->activeCursorGroupIndex() : 0;
        const int srcA = m_trackChCombo->currentData().isValid() ? m_trackChCombo->currentData().toInt()
                                                                 : qMax(0, m_trackChCombo->currentIndex());
        const bool same = m_cursorSameSrcCheck->isChecked();
        const int srcB = same ? srcA : (m_cursorSrcBCombo->currentData().isValid()
                                        ? m_cursorSrcBCombo->currentData().toInt()
                                        : qMax(0, m_cursorSrcBCombo->currentIndex()));
        emit trackChannelChanged(srcA);
        emit cursorSourcesChanged(idx, srcA, srcB, same);
    };
    connect(m_trackChCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, emitSourceChange);
    connect(m_cursorSrcBCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, emitSourceChange);
    connect(m_cursorSameSrcCheck, &QCheckBox::toggled, this, [this, emitSourceChange](bool) {
        if (!m_updating) {
            m_cursorSrcBRow->setVisible(!m_cursorSameSrcCheck->isChecked() &&
                                        m_cursorModeButtons[WaveformWidget::CursorTrack]->isChecked());
            emitSourceChange();
        }
    });
    connect(m_trackAllVisibleCheck, &QCheckBox::toggled, this, [this](bool on) {
        if (!m_updating) emit cursorTrackAllVisibleChanged(on);
    });

    m_cursorSnapRow = new QWidget(box);
    auto *snapLay = new QHBoxLayout(m_cursorSnapRow);
    snapLay->setContentsMargins(0, 0, 0, 0);
    snapLay->setSpacing(4);
    m_cursorSnapPeakBtn = new QPushButton(QStringLiteral("峰/谷"), m_cursorSnapRow);
    m_cursorSnapPeakBtn->setObjectName(QStringLiteral("cursorSnapPeakBtn"));
    m_cursorSnapRiseBtn = new QPushButton(QStringLiteral("上升 10-90%"), m_cursorSnapRow);
    m_cursorSnapRiseBtn->setObjectName(QStringLiteral("cursorSnapRiseBtn"));
    m_cursorSnapFallBtn = new QPushButton(QStringLiteral("下降 90-10%"), m_cursorSnapRow);
    m_cursorSnapFallBtn->setObjectName(QStringLiteral("cursorSnapFallBtn"));
    for (auto *sb : {m_cursorSnapPeakBtn, m_cursorSnapRiseBtn, m_cursorSnapFallBtn}) {
        sb->setStyleSheet(compactBtnStyle);
        snapLay->addWidget(sb, 1);
    }
    connect(m_cursorSnapPeakBtn, &QPushButton::clicked, this, [this]() { emit cursorSnapRequested(CursorSnapTarget::PeakValley); });
    connect(m_cursorSnapRiseBtn, &QPushButton::clicked, this, [this]() { emit cursorSnapRequested(CursorSnapTarget::Rising10_90); });
    connect(m_cursorSnapFallBtn, &QPushButton::clicked, this, [this]() { emit cursorSnapRequested(CursorSnapTarget::Falling90_10); });
    m_cursorSnapRow->hide();
    layout->addWidget(m_cursorSnapRow);

    m_cursorValues = new QWidget(box);
    m_cursorValues->setObjectName(QStringLiteral("cursorValues"));
    auto *values = new QGridLayout(m_cursorValues);
    values->setContentsMargins(0, 0, 0, 0);
    values->setSpacing(4);
    values->setColumnStretch(1, 1);
    values->setColumnStretch(2, 1);
    m_cursorXHeader = new QLabel(QStringLiteral("时间 (ms)"), m_cursorValues);
    m_cursorYHeader = new QLabel(QStringLiteral("数值"), m_cursorValues);
    m_cursorXHeader->setAlignment(Qt::AlignCenter);
    m_cursorYHeader->setAlignment(Qt::AlignCenter);
    values->addWidget(m_cursorXHeader, 0, 1);
    values->addWidget(m_cursorYHeader, 0, 2);
    const QString abNames[2] = {QStringLiteral("A"), QStringLiteral("B")};
    for (int i = 0; i < 2; ++i) {
        const int id = i + 1;
        auto *lbl = new QLabel(abNames[i], m_cursorValues);
        lbl->setAlignment(Qt::AlignCenter);
        m_cursorRowLabels[i] = lbl;
        values->addWidget(lbl, id, 0);
        auto *x = new QDoubleSpinBox(m_cursorValues);
        auto *y = new QDoubleSpinBox(m_cursorValues);
        x->setObjectName(QStringLiteral("cursorTime%1").arg(id));
        y->setObjectName(QStringLiteral("cursorVoltage%1").arg(id));
        x->setRange(-1e12, 1e12);
        y->setRange(-1e7, 1e7);
        for (auto *field : {x, y}) {
            field->setDecimals(4);
            field->setButtonSymbols(QAbstractSpinBox::NoButtons);
            field->setKeyboardTracking(false);
            field->setAlignment(Qt::AlignRight);
            field->setMinimumSize(70, 24);
            field->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        }
        x->setStyleSheet(QStringLiteral(
            "QDoubleSpinBox { color:#8FD3EE; background:#0D131D; border:1px solid #35475E;"
            " border-radius:2px; padding:2px 4px; font-family:\"Consolas\", monospace; }"));
        y->setStyleSheet(QStringLiteral(
            "QDoubleSpinBox { color:#D3AFD8; background:#0D131D; border:1px solid #35475E;"
            " border-radius:2px; padding:2px 4px; font-family:\"Consolas\", monospace; }"));
        values->addWidget(x, id, 1);
        values->addWidget(y, id, 2);
        m_cursorX[i] = x;
        m_cursorY[i] = y;
        connect(x, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this, id](double v) {
            if (m_updating || !m_bound) return;
            const int gi = m_bound->activeCursorGroupIndex();
            m_bound->setCursorGroupValueX(gi, id, v);
            emit cursorValueEdited(gi, id, false, v);
        });
        connect(y, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this, id, y](double v) {
            if (m_updating || !m_bound || y->isReadOnly()) return;
            const int gi = m_bound->activeCursorGroupIndex();
            m_bound->setCursorGroupValueY(gi, id, v);
            emit cursorValueEdited(gi, id, true, v);
        });
    }
    m_cursorDelta = new QLabel(m_cursorValues);
    m_cursorDelta->setObjectName(QStringLiteral("cursorDelta"));
    m_cursorDelta->setWordWrap(true);
    m_cursorDelta->setStyleSheet(QStringLiteral("color:#D7E4F4; padding:2px 0; font-family:\"Consolas\", monospace;"));
    values->addWidget(m_cursorDelta, 3, 0, 1, 3);
    layout->addWidget(m_cursorValues);
    syncCursorMode(WaveformWidget::CursorOff);
    return box;
}

void ParameterPanel::bindWidget(WaveformWidget *w)
{
    if (m_bound == w) return;
    if (m_bound) disconnect(m_bound, nullptr, this, nullptr);
    m_bound = w;
    if (!w) {
        syncCursorMode(WaveformWidget::CursorOff);
        return;
    }
    refreshCursorSources();
    syncTrackSourceUi(w->trackChannel());
    // cursorStateChanged 已覆盖全部 X/Y 光标变更，避免拖拽期间单帧 3-5x 重复同步
    connect(w, &WaveformWidget::cursorModeChanged, this, &ParameterPanel::syncCursorMode);
    connect(w, &WaveformWidget::cursorStateChanged, this, &ParameterPanel::syncCursorUiFromWidget);
    syncCursorUiFromWidget();
    w->refreshCursorReadouts();
}

void ParameterPanel::syncAcqDisplayUi(AcqProcessMode proc, int avgCount, TraceRenderMode render,
                                      int persistMs, bool xy, int xyX, int xyY, bool autoRoll)
{
    const bool prev = m_updating;
    m_updating = true;
    m_acqProcessCombo->setCurrentIndex(static_cast<int>(proc));
    m_avgCountRow->setVisible(proc == AcqProcessMode::Average);
    if (m_avgCountLabel) m_avgCountLabel->setVisible(proc == AcqProcessMode::Average);
    m_resetAccumBtn->setVisible(proc == AcqProcessMode::Average || proc == AcqProcessMode::Envelope);
    int avgIdx = m_avgCountCombo->findData(avgCount);
    if (avgIdx >= 0) m_avgCountCombo->setCurrentIndex(avgIdx);
    m_autoRollBtn->setChecked(autoRoll);
    m_renderModeBtns[qBound(0, static_cast<int>(render), 2)]->setChecked(true);
    int pIdx = m_persistCombo->findData(persistMs);
    if (pIdx < 0) {
        if (persistMs == 0) {
            pIdx = m_persistCombo->findData(0);
        } else if (persistMs < 0) {
            pIdx = m_persistCombo->findData(-1);
        } else {
            int bestDiff = std::numeric_limits<int>::max();
            for (int i = 0; i < m_persistCombo->count(); ++i) {
                const int itemMs = m_persistCombo->itemData(i).toInt();
                if (itemMs <= 0) continue;
                const int diff = std::abs(itemMs - persistMs);
                if (diff < bestDiff) {
                    bestDiff = diff;
                    pIdx = i;
                }
            }
        }
    }
    if (pIdx >= 0) m_persistCombo->setCurrentIndex(pIdx);
    m_clearPersistBtn->setVisible(persistMs != 0);
    m_coordModeBtns[xy ? 1 : 0]->setChecked(true);
    m_xySourceRow->setVisible(xy);
    if (m_xySourceLabel) m_xySourceLabel->setVisible(xy);
    if (xyX >= 0 && xyX < m_xyChXCombo->count()) m_xyChXCombo->setCurrentIndex(xyX);
    if (xyY >= 0 && xyY < m_xyChYCombo->count()) m_xyChYCombo->setCurrentIndex(xyY);
    m_updating = prev;
}

void ParameterPanel::syncMathUi(const MathConfig &cfg)
{
    const bool prev = m_updating;
    m_updating = true;
    m_mathOpCombo->setCurrentIndex(static_cast<int>(cfg.op));
    m_mathSrcACombo->setCurrentIndex(qBound(0, cfg.srcA, 31));
    m_mathSrcBCombo->setCurrentIndex(qBound(0, cfg.srcB, 31));
    m_mathSrcBRow->setVisible(static_cast<int>(cfg.op) <= 2);
    if (m_mathSrcBLabel) m_mathSrcBLabel->setVisible(static_cast<int>(cfg.op) <= 2);
    m_mathScaleSpin->setValue(cfg.scalePerDiv);
    m_mathOffsetSpin->setValue(cfg.offsetVal);
    m_updating = prev;
}

void ParameterPanel::syncFftUi(const FftConfig &cfg)
{
    const bool prev = m_updating;
    m_updating = true;
    m_fftSrcCombo->setCurrentIndex(qBound(0, cfg.sourceCh, 31));
    m_fftWindowCombo->setCurrentIndex(static_cast<int>(cfg.window));
    m_fftUnitCombo->setCurrentIndex(cfg.unitDbv ? 0 : 1);
    m_fftPointsCombo->setCurrentIndex(qMax(0, m_fftPointsCombo->findData(cfg.samplePoints)));
    m_fftStartHz->setValue(cfg.startHz);
    m_fftStopHz->setValue(cfg.stopHz);
    m_updating = prev;
}

void ParameterPanel::syncRefUi(int slot, bool valid, bool visible, const QString &label)
{
    if (slot < 0 || slot > 1) return;
    const bool prev = m_updating;
    m_updating = true;
    auto &r = m_refRows[slot];
    r.status->setText(valid ? label : QStringLiteral("R%1: 空").arg(slot + 1));
    r.toggleVis->setEnabled(valid);
    r.toggleVis->setChecked(valid && visible);
    r.clear->setEnabled(valid);
    m_updating = prev;
}

void ParameterPanel::populateCursorSourceCombo(QComboBox *combo, int selectedSrc)
{
    if (!combo) return;
    const QSignalBlocker b(combo);
    QList<int> sources = m_bound ? m_bound->availableCursorSources() : QList<int>{0};
    const bool missingSelected = !sources.contains(selectedSrc);
    const int desiredCount = sources.size() + (missingSelected ? 1 : 0);
    bool same = (combo->count() == desiredCount);
    if (same) {
        for (int i = 0; i < sources.size(); ++i) {
            if (combo->itemData(i).toInt() != sources.at(i) ||
                combo->itemText(i) != cursorSourceLabel(sources.at(i))) {
                same = false;
                break;
            }
        }
        if (same && missingSelected) {
            const int last = sources.size();
            if (combo->itemData(last).toInt() != selectedSrc ||
                combo->itemText(last) != cursorSourceLabel(selectedSrc) + QStringLiteral(" (未显示)")) {
                same = false;
            }
        }
    }
    if (!same) {
        combo->clear();
        for (int s : sources)
            combo->addItem(cursorSourceLabel(s), s);
        if (missingSelected)
            combo->addItem(cursorSourceLabel(selectedSrc) + QStringLiteral(" (未显示)"), selectedSrc);
    }
    const int idx = combo->findData(selectedSrc);
    if (idx >= 0 && combo->currentIndex() != idx) combo->setCurrentIndex(idx);
}

void ParameterPanel::refreshCursorSources()
{
    if (!m_bound) return;
    const CursorWorkspaceState &st = m_bound->cursorState();
    const int gi = qBound(0, st.activeGroup, qMax(0, st.groups.size() - 1));
    const CursorGroup g = st.groups.value(gi);
    populateCursorSourceCombo(m_trackChCombo, g.sourceA);
    populateCursorSourceCombo(m_cursorSrcBCombo, g.effectiveSourceB());
}

void ParameterPanel::syncTrackSourceUi(int ch)
{
    const QSignalBlocker block(m_trackChCombo);
    const int idx = m_trackChCombo->findData(ch);
    if (idx >= 0) m_trackChCombo->setCurrentIndex(idx);
}

void ParameterPanel::updateEdgeButtons(int trigMode)
{
    if (trigMode == 2) {
        m_trigEdgeBtns[0]->setText(QStringLiteral("正脉冲"));
        m_trigEdgeBtns[1]->setText(QStringLiteral("负脉冲"));
    } else {
        m_trigEdgeBtns[0]->setText(QStringLiteral("↑ 上升沿"));
        m_trigEdgeBtns[1]->setText(QStringLiteral("↓ 下降沿"));
    }
}

void ParameterPanel::setTriggerChannelCount(int count)
{
    if (!m_srcCombo) return;
    const int clamped = qBound(1, count, int(WD6522_CHANNEL_COUNT));
    if (m_srcCombo->count() == clamped) return;
    const bool prev = m_updating;
    m_updating = true;
    const int cur = m_srcCombo->currentIndex();
    m_srcCombo->clear();
    for (int ch = 0; ch < clamped; ++ch)
        m_srcCombo->addItem(QStringLiteral("CH%1").arg(ch));
    m_srcCombo->setCurrentIndex(qBound(0, cur, clamped - 1));
    m_updating = prev;
}

void ParameterPanel::syncTriggerUi(int mode, int source, int edge, double level)
{
    const bool prev = m_updating;
    m_updating = true;
    const int idx = qBound(0, mode, 2);
    m_trigModeIndex = idx;
    m_trigModeBtns[idx]->setChecked(true);
    m_triggerInputs->setVisible(idx > 0);
    m_pulseRangeRow->setVisible(idx == 2);
    if (m_pulseRangeLabel) m_pulseRangeLabel->setVisible(idx == 2);
    updateEdgeButtons(idx);
    if (source >= 0 && source < m_srcCombo->count()) m_srcCombo->setCurrentIndex(source);
    const int eIdx = qBound(0, edge, 1);
    m_trigEdgeIndex = eIdx;
    m_trigEdgeBtns[eIdx]->setChecked(true);
    if (!m_levelSpin->hasFocus()) m_levelSpin->setValue(level);
    refreshTriggerDiagram();
    m_updating = prev;
}

void ParameterPanel::syncPulseRangeUi(double minUs, double maxUs)
{
    const bool prev = m_updating;
    m_updating = true;
    if (!m_pulseMinSpin->hasFocus()) m_pulseMinSpin->setValue(minUs);
    if (!m_pulseMaxSpin->hasFocus()) m_pulseMaxSpin->setValue(maxUs);
    refreshTriggerDiagram();
    m_updating = prev;
}

void ParameterPanel::refreshTriggerDiagram()
{
    if (auto *diag = dynamic_cast<TriggerDiagramWidget *>(m_trigDiagram)) {
        const int src = m_srcCombo ? qMax(0, m_srcCombo->currentIndex()) : 0;
        const double lvl = m_levelSpin ? m_levelSpin->value() : 0.0;
        const double pMin = m_pulseMinSpin ? m_pulseMinSpin->value() : 1.0;
        const double pMax = m_pulseMaxSpin ? m_pulseMaxSpin->value() : 100.0;
        diag->setState(m_trigModeIndex, src, m_trigEdgeIndex, lvl, pMin, pMax);
    }
}

void ParameterPanel::syncAxisScaleUi(double timeScaleMs, double hPosMs,
                                     double vPerDiv, double vOffsetVal,
                                     bool perChannel, const QString &vertTargetLabel,
                                     const QString &vertUnit)
{
    if (!m_axisHDivSpin || !m_axisHPosSpin || !m_axisVDivSpin || !m_axisVOffSpin) return;
    const bool prev = m_updating;
    m_updating = true;
    m_axisTimeScaleMs = timeScaleMs;
    m_axisHPosMs = hPosMs;
    m_axisVPerDiv = vPerDiv;

    if (m_axisVModeLbl) {
        const QString lblTxt = perChannel
            ? QStringLiteral("叠加垂直 · 焦点 %1").arg(vertTargetLabel)
            : QStringLiteral("共轴垂直刻度（全屏统一）");
        if (m_axisVModeLbl->text() != lblTxt)
            m_axisVModeLbl->setText(lblTxt);
        const QVariant prevMode = m_axisVModeLbl->property("perChannelStyle");
        if (!prevMode.isValid() || prevMode.toBool() != perChannel) {
            m_axisVModeLbl->setProperty("perChannelStyle", perChannel);
            m_axisVModeLbl->setStyleSheet(perChannel
                ? QStringLiteral("color:#7DD3FC; font-size:11px; font-weight:bold; background:transparent;")
                : QStringLiteral("color:#6EE7B7; font-size:11px; font-weight:bold; background:transparent;"));
        }
    }

    int hUnit = 2;
    double hVal = timeScaleMs;
    AxisScaleFlyoutPopup::splitTimeMs(timeScaleMs, hVal, hUnit, 2);
    if (!m_axisHDivSpin->hasFocus() && !m_axisHDivUnit->hasFocus()) {
        m_axisHDivUnit->setCurrentIndex(hUnit);
        m_axisHDivSpin->setValue(hVal);
    }

    int posUnit = hUnit;
    double posVal = hPosMs;
    AxisScaleFlyoutPopup::splitTimeMs(hPosMs, posVal, posUnit, hUnit);
    if (!m_axisHPosSpin->hasFocus() && !m_axisHPosUnit->hasFocus()) {
        m_axisHPosUnit->setCurrentIndex(posUnit);
        m_axisHPosSpin->setValue(posVal);
    }

    const QString u = vertUnit.isEmpty() ? QStringLiteral("V") : vertUnit;
    const QString vSuf = QStringLiteral(" %1/div").arg(u);
    const QString oSuf = QStringLiteral(" %1").arg(u);
    if (!m_axisVDivSpin->hasFocus()) {
        if (m_axisVDivSpin->suffix() != vSuf) m_axisVDivSpin->setSuffix(vSuf);
        m_axisVDivSpin->setValue(vPerDiv);
    }
    if (!m_axisVOffSpin->hasFocus()) {
        if (m_axisVOffSpin->suffix() != oSuf) m_axisVOffSpin->setSuffix(oSuf);
        m_axisVOffSpin->setValue(vOffsetVal);
    }

    m_updating = prev;
}

void ParameterPanel::setTriggerConfiguration(bool locked, const QString &hint)
{
    if (m_trigModeWrap->isEnabled() != !locked) m_trigModeWrap->setEnabled(!locked);
    if (m_triggerInputs->isEnabled() != !locked) m_triggerInputs->setEnabled(!locked);
    if (m_triggerHint->text() != hint) m_triggerHint->setText(hint);
    const bool showHint = !hint.isEmpty();
    if (!m_triggerHint->isHidden() != showHint) m_triggerHint->setVisible(showHint);
}

void ParameterPanel::setTriggerPolicy(bool automatic, bool available)
{
    const bool prev = m_updating;
    m_updating = true;
    const int targetIdx = (automatic && available) ? 1 : 0;
    m_trigPolicyIndex = targetIdx;
    m_trigPolicyBtns[targetIdx]->setChecked(true);
    for (int i = 0; i < 2; ++i)
        if (m_trigPolicyBtns[i]->isEnabled() != available) m_trigPolicyBtns[i]->setEnabled(available);
    m_updating = prev;
}

void ParameterPanel::setForceTriggerAvailable(bool visible, bool enabled, const QString &hint)
{
    if (!m_forceTrigger->isHidden() != visible) m_forceTrigger->setVisible(visible);
    if (m_forceTrigger->isEnabled() != enabled) m_forceTrigger->setEnabled(enabled);
    if (m_forceTrigger->toolTip() != hint) m_forceTrigger->setToolTip(hint);
}

void ParameterPanel::setTrigStateText(const QString &state)
{
    QString status = state.trimmed();
    if (status.isEmpty()) status = QStringLiteral("空闲");
    QString color = QStringLiteral("#B0C4DE");
    if (state == QStringLiteral("WAIT") || state == QStringLiteral("等待触发")) {
        status = QStringLiteral("等待触发");
        color = QStringLiteral("#F6BF72");
    } else if (state == QStringLiteral("自动补采")) {
        status = QStringLiteral("自动补采");
        color = QStringLiteral("#F6BF72");
    } else if (state == QStringLiteral("TRIG") || state == QStringLiteral("已触发")) {
        status = QStringLiteral("已触发");
        color = QStringLiteral("#79D6B2");
    } else if (state == QStringLiteral("软件触发") || state == QStringLiteral("强制触发")) {
        status = state;
        color = QStringLiteral("#79D6B2");
    } else if (state == QStringLiteral("STOP") || state == QStringLiteral("已停止")) {
        status = QStringLiteral("已停止");
    }
    if (m_lastTrigStatusText == status && m_lastTrigStatusColor == color) return;
    m_lastTrigStatusText = status;
    m_lastTrigStatusColor = color;
    m_stateLabel->setText(QStringLiteral("● %1").arg(status));
    m_stateLabel->setStyleSheet(QStringLiteral(
        "background:#0D131D; color:%1; border:1px solid #2A3A4F; border-radius:2px; padding:3px;").arg(color));
}

void ParameterPanel::setMode(Mode mode, bool triggered, bool archive)
{
    if (m_mode != mode || m_archive != archive) {
        if (mode == Mode::Recording) {
            setRecordingStatus(archive
                ? QStringLiteral("状态：等待开始记录\n已存：--  ·  时长：00:00:00")
                : QStringLiteral("状态：等待开始采集\n已存：--  ·  时长：00:00:00"), false);
        }
    }
    m_mode = mode;
    m_archive = archive;
    const bool live = (mode == Mode::Scope || mode == Mode::Recording);
    const bool recording = (mode == Mode::Recording);
    const bool recordReplay = (mode == Mode::RecordReplay);

    m_recordStatus->setVisible(recording);
    m_triggerGroup->setVisible(live && triggered);
    m_acqBox->setVisible(live);
    if (m_persistRowLabel) m_persistRowLabel->setVisible(live);
    if (m_persistRowWidget) m_persistRowWidget->setVisible(live);
    m_recordMathHint->setVisible(recordReplay);
    if (m_mathGroup) m_mathGroup->setVisible(!recordReplay);
    if (m_refGroup) m_refGroup->setVisible(!recordReplay);
    if (m_fftGroup) m_fftGroup->setVisible(true);
}

void ParameterPanel::setRecordingStatus(const QString &text, bool warning)
{
    if (!m_recordStatus) return;
    if (m_recordStatus->text() != text) m_recordStatus->setText(text);
    const QString style = warning
        ? QStringLiteral("color:#FCA5A5; background:#3A161A; border:1px solid #991B1B; border-radius:3px;"
                         " padding:5px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace;"
                         " font-size:11px; font-weight:bold;")
        : QStringLiteral("color:#7FE0FF; background:#0F1722; border:1px solid #24384E; border-radius:3px;"
                         " padding:5px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace;"
                         " font-size:11px;");
    if (m_recordStatus->styleSheet() != style) m_recordStatus->setStyleSheet(style);
}

void ParameterPanel::emitMathConfig()
{
    MathConfig cfg;
    cfg.op = static_cast<MathOp>(qBound(0, m_mathOpCombo->currentIndex(), 5));
    cfg.srcA = m_mathSrcACombo->currentIndex();
    cfg.srcB = m_mathSrcBCombo->currentIndex();
    cfg.scalePerDiv = m_mathScaleSpin->value();
    cfg.offsetVal = m_mathOffsetSpin->value();
    emit mathConfigChanged(cfg);
}

void ParameterPanel::emitFftConfig()
{
    FftConfig cfg;
    cfg.sourceCh = m_fftSrcCombo->currentIndex();
    cfg.window = static_cast<FftWindow>(qBound(0, m_fftWindowCombo->currentIndex(), 4));
    cfg.unitDbv = (m_fftUnitCombo->currentIndex() == 0);
    cfg.samplePoints = m_fftPointsCombo->currentData().toInt();
    cfg.startHz = m_fftStartHz->value();
    cfg.stopHz = m_fftStopHz->value();
    emit fftConfigChanged(cfg);
}

void ParameterPanel::onCursorXChanged(int cursorId, double timeUs)
{
    Q_UNUSED(cursorId);
    Q_UNUSED(timeUs);
    if (m_bound && !m_updating)
        syncCursorUiFromWidget();
}

void ParameterPanel::onCursorYChanged(int cursorId, double voltage)
{
    Q_UNUSED(cursorId);
    Q_UNUSED(voltage);
    if (m_bound && !m_updating)
        syncCursorUiFromWidget();
}

void ParameterPanel::updateCursorDelta()
{
    if (!m_bound) {
        m_cursorDelta->clear();
        return;
    }
    updateCursorDelta(m_bound->activeCursorReadout());
}

void ParameterPanel::updateCursorDelta(const CursorGroupReadout &ro)
{
    if (ro.mode == WaveformWidget::CursorOff) {
        if (!m_cursorDelta->text().isEmpty()) m_cursorDelta->clear();
        return;
    }

    QStringList lines;
    if (ro.xyPlotMode) {
        QStringList p1;
        if (ro.mode == 1 || ro.mode == 3 || ro.mode == 4)
            p1 << QStringLiteral("ΔX %1").arg(ScopeDsp::formatSiValue(qAbs(ro.deltaX), ro.unitX, 4));
        if (ro.mode == 2 || ro.mode == 3)
            p1 << QStringLiteral("ΔY %1").arg(ScopeDsp::formatSiValue(qAbs(ro.deltaY), ro.unitY, 4));
        if (ro.mode == 3)
            p1 << QStringLiteral("ΔY/ΔX %1").arg(formatSlopeSi(ro.slope, ro.unitY, false));
        if (!p1.isEmpty()) lines << p1.join(QStringLiteral(" · "));
        if (ro.hasPolar && ro.mode == 3) {
            lines << QStringLiteral("R1 %1 (%2°) · R2 %3 (%4°)")
                         .arg(ScopeDsp::formatSiValue(ro.rA, ro.unitY, 4))
                         .arg(ro.thetaADeg, 0, 'f', 1)
                         .arg(ScopeDsp::formatSiValue(ro.rB, ro.unitY, 4))
                         .arg(ro.thetaBDeg, 0, 'f', 1);
            lines << QStringLiteral("ΔR %1 · Δθ %2°")
                         .arg(ScopeDsp::formatSiValue(ro.deltaR, ro.unitY, 4))
                         .arg(ro.deltaThetaDeg, 0, 'f', 1);
        }
    } else {
        const bool showX = (ro.mode == 1 || ro.mode == 3 || ro.mode == 4);
        const bool showY = (ro.mode == 2 || ro.mode == 3 || ro.mode == 4);
        QStringList row1, row2;
        if (showX) {
            row1 << QStringLiteral("Δt %1").arg(ScopeDsp::formatSiValue(qAbs(ro.deltaX) / 1000.0, QStringLiteral("s"), 4));
            if (std::isfinite(ro.invDeltaX))
                row1 << QStringLiteral("1/Δt %1").arg(ScopeDsp::formatSiValue(ro.invDeltaX, QStringLiteral("Hz"), 4));
        }
        if (showY) {
            const QString dVStr = (ro.validA && ro.validB)
                ? ScopeDsp::formatSiValue(qAbs(ro.deltaY), ro.unitY, 4) : QStringLiteral("--");
            row2 << QStringLiteral("ΔV %1").arg(dVStr);
        }
        if ((ro.mode == 3 || ro.mode == 4) && std::isfinite(ro.slope))
            row2 << QStringLiteral("斜率 %1").arg(formatSlopeSi(ro.slope, ro.unitY, true));
        if (!row1.isEmpty()) lines << row1.join(QStringLiteral(" · "));
        if (!row2.isEmpty()) lines << row2.join(QStringLiteral(" · "));
    }
    const QString deltaText = lines.join(QLatin1Char('\n'));
    if (m_cursorDelta->text() != deltaText)
        m_cursorDelta->setText(deltaText);
}

void ParameterPanel::syncCursorUiFromWidget()
{
    if (!m_bound) {
        syncCursorMode(WaveformWidget::CursorOff);
        return;
    }
    const bool prev = m_updating;
    m_updating = true;

    const CursorWorkspaceState &st = m_bound->cursorState();
    const int nGroups = st.groups.size();
    const int gi = qBound(0, st.activeGroup, qMax(0, nGroups - 1));
    const CursorGroup g = st.groups.value(gi);
    const CursorGroupReadout ro = m_bound->activeCursorReadout();
    const bool xyPlot = m_bound->xyEnabled();

    for (int i = 0; i < kMaxCursorGroups; ++i) {
        if (!m_cursorGroupBtns[i]) continue;
        m_cursorGroupBtns[i]->setVisible(i < nGroups);
        m_cursorGroupBtns[i]->setChecked(i == gi);
        if (i < nGroups) {
            const auto &gg = st.groups.at(i);
            const QString tag = (gg.mode == 0) ? QStringLiteral("关")
                              : (gg.mode == 1) ? QStringLiteral("X")
                              : (gg.mode == 2) ? QStringLiteral("Y")
                              : (gg.mode == 3) ? QStringLiteral("XY")
                              : QStringLiteral("跟");
            m_cursorGroupBtns[i]->setText(QStringLiteral("G%1·%2").arg(gg.id).arg(tag));
        }
    }
    if (m_cursorAddBtn) m_cursorAddBtn->setEnabled(nGroups < kMaxCursorGroups);
    if (m_cursorRemoveBtn) m_cursorRemoveBtn->setEnabled(nGroups > 1);
    if (m_cursorCardBtn) m_cursorCardBtn->setChecked(st.showReadoutCard);

    const int m = qBound(0, g.mode, 4);
    m_cursorModeButtons[m]->setChecked(true);
    const bool active = (m != WaveformWidget::CursorOff);
    const bool showX = (m == WaveformWidget::CursorX || m == WaveformWidget::CursorAll || m == WaveformWidget::CursorTrack);
    const bool showY = (m == WaveformWidget::CursorY || m == WaveformWidget::CursorAll || m == WaveformWidget::CursorTrack);
    const bool track = (m == WaveformWidget::CursorTrack);

    if (m_cursorCtrlRow) m_cursorCtrlRow->setVisible(active);
    if (m_cursorAnchorBtns[int(st.anchor)]) m_cursorAnchorBtns[int(st.anchor)]->setChecked(true);
    if (m_cursorLinkBtn) m_cursorLinkBtn->setChecked(g.linkDelta);

    if (m_cursorSourceArea) m_cursorSourceArea->setVisible(active);
    if (m_xySourceInfoLabel) {
        m_xySourceInfoLabel->setVisible(active && xyPlot);
        if (xyPlot) {
            m_xySourceInfoLabel->setText(QStringLiteral("XY 坐标源：X=CH%1 · Y=CH%2")
                                             .arg(m_bound->xyChannelX()).arg(m_bound->xyChannelY()));
        }
    }

    const bool showSourceRow = active && !xyPlot && (track || showY);
    if (m_trackSourceRow) m_trackSourceRow->setVisible(showSourceRow);
    if (m_cursorSrcALabel) m_cursorSrcALabel->setText(track ? QStringLiteral("A 源") : QStringLiteral("参考源"));
    if (m_cursorSameSrcCheck) {
        m_cursorSameSrcCheck->setVisible(track);
        m_cursorSameSrcCheck->setChecked(g.sameSource);
    }
    populateCursorSourceCombo(m_trackChCombo, g.sourceA);
    populateCursorSourceCombo(m_cursorSrcBCombo, g.effectiveSourceB());
    if (m_cursorSrcBRow) m_cursorSrcBRow->setVisible(active && !xyPlot && track && !g.sameSource);
    if (m_trackAllVisibleCheck) {
        m_trackAllVisibleCheck->setVisible(active && !xyPlot && track);
        m_trackAllVisibleCheck->setChecked(st.trackAllVisible);
    }
    if (m_cursorSnapRow) {
        m_cursorSnapRow->setVisible(active && !xyPlot && showX);
    }

    m_cursorXHeader->setVisible(showX);
    m_cursorYHeader->setVisible(showY);
    if (xyPlot) {
        m_cursorXHeader->setText(QStringLiteral("CH%1 (%2)").arg(m_bound->xyChannelX()).arg(ro.unitX));
        m_cursorYHeader->setText(QStringLiteral("CH%1 (%2)").arg(m_bound->xyChannelY()).arg(ro.unitY));
    } else {
        m_cursorXHeader->setText(QStringLiteral("时间 (ms)"));
        m_cursorYHeader->setText(track ? QStringLiteral("跟踪值") : QStringLiteral("数值"));
    }

    const auto cols = cursorGroupColors(g.id);
    const QColor rowCols[2] = {cols.first, cols.second};
    const double xVals[2] = {ro.xA, ro.xB};
    const double yVals[2] = {ro.yA, ro.yB};
    const bool valOk[2] = {ro.validA, ro.validB};
    const int srcs[2] = {ro.sourceA, ro.sourceB};

    for (int i = 0; i < 2; ++i) {
        if (m_cursorRowLabels[i]) {
            m_cursorRowLabels[i]->setVisible(active);
            const QString rowText = QStringLiteral("%1%2").arg(i == 0 ? QStringLiteral("A") : QStringLiteral("B")).arg(g.id);
            if (m_cursorRowLabels[i]->text() != rowText)
                m_cursorRowLabels[i]->setText(rowText);
            const QString colorName = rowCols[i].name();
            if (m_lastCursorRowColor[i] != colorName) {
                m_lastCursorRowColor[i] = colorName;
                m_cursorRowLabels[i]->setStyleSheet(QStringLiteral("color:%1; font-weight:bold;").arg(colorName));
            }
        }
        m_cursorX[i]->setVisible(showX);
        m_cursorY[i]->setVisible(showY);
        m_cursorY[i]->setReadOnly(!xyPlot && track);
        if (showX) {
            const int xDecimals = (!xyPlot && m_bound->timeScaleMs() < 0.001) ? 6 : 4;
            if (m_cursorX[i]->decimals() != xDecimals)
                m_cursorX[i]->setDecimals(xDecimals);
            const double xStep = xyPlot
                ? qMax(0.0001, m_bound->effectiveVerticalScale(m_bound->xyChannelX()) / 100.0)
                : qMax(1e-7, m_bound->timeScaleMs() / 100.0);
            m_cursorX[i]->setSingleStep(xStep);
            m_cursorX[i]->setValue(std::isfinite(xVals[i]) ? xVals[i] : 0.0);
        }
        if (showY) {
            const int vSrc = xyPlot ? m_bound->xyChannelY() : srcs[i];
            m_cursorY[i]->setSingleStep(qMax(0.0001, m_bound->effectiveVerticalScale(vSrc) / 100.0));
            if (!xyPlot && track && !valOk[i]) {
                m_cursorY[i]->setSpecialValueText(QStringLiteral("--"));
                m_cursorY[i]->setValue(m_cursorY[i]->minimum());
            } else {
                m_cursorY[i]->setSpecialValueText(QString());
                m_cursorY[i]->setValue(std::isfinite(yVals[i]) ? yVals[i] : 0.0);
            }
        }
    }
    m_cursorValues->setVisible(active);
    updateCursorDelta(ro);
    m_updating = prev;
}

void ParameterPanel::syncCursorMode(int mode)
{
    if (m_bound) {
        syncCursorUiFromWidget();
        return;
    }
    const bool prev = m_updating;
    m_updating = true;
    const int m = qBound(0, mode, 4);
    m_cursorModeButtons[m]->setChecked(true);
    const bool active = (m != WaveformWidget::CursorOff);
    const bool x = m == WaveformWidget::CursorX || m == WaveformWidget::CursorAll || m == WaveformWidget::CursorTrack;
    const bool y = m == WaveformWidget::CursorY || m == WaveformWidget::CursorAll || m == WaveformWidget::CursorTrack;
    const bool track = (m == WaveformWidget::CursorTrack);
    if (m_cursorCtrlRow) m_cursorCtrlRow->setVisible(false);
    if (m_cursorSourceArea) m_cursorSourceArea->setVisible(active && (track || y));
    if (m_trackSourceRow) m_trackSourceRow->setVisible(active && (track || y));
    if (m_cursorSrcBRow) m_cursorSrcBRow->setVisible(false);
    if (m_trackAllVisibleCheck) m_trackAllVisibleCheck->setVisible(false);
    if (m_cursorSnapRow) m_cursorSnapRow->setVisible(false);
    m_cursorXHeader->setVisible(x);
    m_cursorYHeader->setVisible(y);
    m_cursorYHeader->setText(track ? QStringLiteral("跟踪值") : QStringLiteral("数值"));
    for (int i = 0; i < 2; ++i) {
        if (m_cursorRowLabels[i]) m_cursorRowLabels[i]->setVisible(active);
        m_cursorX[i]->setVisible(x);
        m_cursorY[i]->setVisible(y);
        m_cursorY[i]->setReadOnly(track);
    }
    m_cursorValues->setVisible(x || y);
    updateCursorDelta();
    m_updating = prev;
}

void ParameterPanel::setScopeAll(bool all)
{
    if (m_scopeAll == all) return;
    m_scopeAll = all;
}

void ParameterPanel::setScopeSummary(const QString &text)
{
    m_scopeSummary = text;
}
