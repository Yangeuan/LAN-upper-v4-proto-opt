#include "channel_inspector.h"
#include "scope_icons.h"
#include "scope_quick_bar.h"
#include "voltageconverter.h"

#include <QAbstractButton>
#include <QButtonGroup>
#include <QColorDialog>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <cmath>
#include <functional>

namespace {

class Scale125SpinBox : public QDoubleSpinBox
{
public:
    using QDoubleSpinBox::QDoubleSpinBox;

    void stepBy(int steps) override
    {
        const double direction = steps > 0 ? 1.0 : -1.0;
        double v = qMax(0.0001, value());
        for (int i = 0; i < std::abs(steps); ++i) {
            const double decade = std::pow(10.0, std::floor(std::log10(v)));
            const double limit = v * (1.0 + direction * 1e-9);
            double next = steps > 0 ? maximum() : minimum();
            for (double mult : {0.5, 1.0, 2.0, 5.0, 10.0, 20.0}) {
                const double cand = mult * decade;
                if (steps > 0 && cand > limit) next = qMin(next, cand);
                if (steps < 0 && cand < limit) next = qMax(next, cand);
            }
            v = next;
        }
        setValue(v);
    }
};

class ChannelToggleSwitch final : public QAbstractButton
{
public:
    explicit ChannelToggleSwitch(const QColor &accent, QWidget *parent = nullptr)
        : QAbstractButton(parent), m_accent(accent)
    {
        setCheckable(true);
        setFixedSize(34, 18);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::NoFocus);
    }

    QSize sizeHint() const override { return QSize(34, 18); }
    QSize minimumSizeHint() const override { return QSize(34, 18); }

    void setAccent(const QColor &c)
    {
        if (m_accent != c) {
            m_accent = c;
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
        const qreal rad = r.height() / 2.0;

        const bool on = isChecked();
        const bool en = isEnabled();
        QColor trackFill = on ? QColor(m_accent.red(), m_accent.green(), m_accent.blue(), en ? 165 : 70)
                              : QColor(0x16, 0x20, 0x2E);
        QColor trackBorder = on ? (en ? m_accent : m_accent.darker(180))
                                : (underMouse() && en ? QColor(0x38, 0xBD, 0xF8) : QColor(0x2B, 0x3C, 0x52));
        p.setPen(QPen(trackBorder, 1.0));
        p.setBrush(trackFill);
        p.drawRoundedRect(r, rad, rad);

        const qreal d = r.height() - 4.0;
        const qreal cx = on ? (r.right() - d - 2.0) : (r.left() + 2.0);
        const QRectF knob(cx, r.top() + 2.0, d, d);
        p.setPen(Qt::NoPen);
        p.setBrush(on ? QColor(0xF8, 0xFA, 0xFC) : QColor(0x6E, 0x82, 0x99));
        p.drawEllipse(knob);
    }

private:
    QColor m_accent;
};

class ClickableCardHeader final : public QWidget
{
public:
    explicit ClickableCardHeader(std::function<void()> onClick, QWidget *parent = nullptr)
        : QWidget(parent), m_onClick(std::move(onClick))
    {
        setCursor(Qt::PointingHandCursor);
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && m_onClick) {
            m_onClick();
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

private:
    std::function<void()> m_onClick;
};

struct RangeOption {
    double nominal;
    uint16_t mask;
};

QVector<RangeOption> allowedRanges(uint8_t cardRange, uint16_t mask)
{
    static const RangeOption r10[] = {
        {0.3125, 1u << 5}, {0.625, 1u << 4}, {1.25, 1u << 3},
        {2.5, 1u << 2}, {5.0, 1u << 1}, {10.0, 1u << 0}
    };
    static const RangeOption r40[] = {
        {1.25, 1u << 5}, {2.5, 1u << 4}, {5.0, 1u << 3},
        {10.0, 1u << 2}, {20.0, 1u << 1}, {40.0, 1u << 0}
    };
    const RangeOption *src = (cardRange == 0) ? r10 : r40;
    QVector<RangeOption> list;
    for (int i = 0; i < 6; ++i)
        if (mask & src[i].mask) list.append(src[i]);
    if (list.isEmpty())
        for (int i = 0; i < 6; ++i) list.append(src[i]);
    return list;
}

QString segBtnCss(int idx, int count)
{
    QString radius;
    if (count <= 1) {
        radius = QStringLiteral("border-radius:4px;");
    } else if (idx == 0) {
        radius = QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px; border-right:none;");
    } else if (idx == count - 1) {
        radius = QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px; border-left:none;");
    } else {
        radius = QStringLiteral("border-radius:0px;");
    }
    return QStringLiteral(
        "QPushButton { background:#0F1722; color:#94A3B8; border:1px solid #26374D;"
        " font-weight:600; font-size:11px; padding:2px 6px; %1 }"
        "QPushButton:hover:enabled { border-color:#38BDF8; color:#F1F5F9; }"
        "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; }"
        "QPushButton:disabled { color:#4E5E72; border-color:#1C2736; background:#0B111A; }")
        .arg(radius);
}

} // namespace

ChannelSidebarWidget::ChannelSidebarWidget(WaveformModel *model, QWidget *parent)
    : QWidget(parent), m_model(model)
{
    auto *outerLay = new QVBoxLayout(this);
    outerLay->setContentsMargins(6, 6, 6, 6);
    outerLay->setSpacing(6);

    // 1. 顶部筛选条（全部 / 已启用 / 全清）
    auto *filterBar = new QHBoxLayout;
    filterBar->setContentsMargins(0, 0, 0, 0);
    filterBar->setSpacing(5);

    auto *filterSeg = new QWidget(this);
    auto *filterSegLay = new QHBoxLayout(filterSeg);
    filterSegLay->setContentsMargins(0, 0, 0, 0);
    filterSegLay->setSpacing(0);
    m_allFilterBtn = new QPushButton(QStringLiteral("全部 32 路"), filterSeg);
    m_allFilterBtn->setObjectName(QStringLiteral("filterAllChannels"));
    m_enabledFilterBtn = new QPushButton(QStringLiteral("已启用"), filterSeg);
    m_enabledFilterBtn->setObjectName(QStringLiteral("filterEnabledChannels"));
    m_clearAllBtn = new QPushButton(QStringLiteral("全清"), this);
    m_clearAllBtn->setObjectName(QStringLiteral("disableAllChannels"));
    m_clearAllBtn->setToolTip(QStringLiteral("停止状态下关闭全部采样通道"));
    auto *filterGroup = new QButtonGroup(this);
    for (int i = 0; i < 2; ++i) {
        auto *btn = (i == 0) ? m_allFilterBtn : m_enabledFilterBtn;
        btn->setCheckable(true);
        btn->setMinimumHeight(25);
        btn->setStyleSheet(segBtnCss(i, 2));
        filterGroup->addButton(btn);
        filterSegLay->addWidget(btn, 1);
    }
    m_allFilterBtn->setChecked(true);
    m_clearAllBtn->setMinimumHeight(25);
    m_clearAllBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#111926; color:#94A3B8; border:1px solid #26374D;"
        " border-radius:4px; padding:2px 9px; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:#E05D6F; color:#FFE4E8; background:#361820; }"
        "QPushButton:disabled { color:#4E5E72; border-color:#1C2736; background:#0B111A; }"));

    filterBar->addWidget(filterSeg, 1);
    filterBar->addWidget(m_clearAllBtn, 0);
    outerLay->addLayout(filterBar);

    // 1b. 共轴模式统一垂直刻度编辑卡片（仅共轴模式自动展示，可直接键入固定 V/div 与偏置）
    m_coaxBox = new QFrame(this);
    m_coaxBox->setObjectName(QStringLiteral("coaxVerticalBox"));
    m_coaxBox->setStyleSheet(QStringLiteral(
        "QFrame#coaxVerticalBox { background:#0B1D22; border:1px solid #1F6B56; border-radius:6px; }"
        "QFrame#coaxVerticalBox QLabel { background:transparent; color:#9FD9C7; font-size:11px; }"));
    auto *coaxLay = new QVBoxLayout(m_coaxBox);
    coaxLay->setContentsMargins(8, 7, 8, 7);
    coaxLay->setSpacing(5);

    auto *coaxTitle = new QLabel(QStringLiteral("共轴统一垂直刻度（全屏）"), m_coaxBox);
    coaxTitle->setStyleSheet(QStringLiteral("color:#6EE7B7; font-size:11px; font-weight:bold; background:transparent;"));
    coaxLay->addWidget(coaxTitle);

    const QString coaxStepCss = QStringLiteral(
        "QPushButton { background:#112A31; color:#D1FAE5; border:1px solid #286B5B;"
        " border-radius:3px; padding:0px; font-size:12px; font-weight:bold; min-width:22px; max-width:22px; min-height:22px; max-height:22px; }"
        "QPushButton:hover { border-color:#34D399; color:#FFFFFF; background:#173C45; }");

    auto *coaxForm = new QFormLayout;
    coaxForm->setContentsMargins(0, 0, 0, 0);
    coaxForm->setHorizontalSpacing(6);
    coaxForm->setVerticalSpacing(4);

    auto *cvRow = new QHBoxLayout;
    cvRow->setContentsMargins(0, 0, 0, 0);
    cvRow->setSpacing(3);
    auto *cvMinus = new QPushButton(QStringLiteral("−"), m_coaxBox);
    cvMinus->setStyleSheet(coaxStepCss);
    cvMinus->setCursor(Qt::PointingHandCursor);
    m_coaxVoltDivSpin = new Scale125SpinBox(m_coaxBox);
    m_coaxVoltDivSpin->setObjectName(QStringLiteral("coaxVoltDivSpin"));
    m_coaxVoltDivSpin->setRange(0.001, 1000000.0);
    m_coaxVoltDivSpin->setDecimals(3);
    m_coaxVoltDivSpin->setValue(1.0);
    m_coaxVoltDivSpin->setSuffix(QStringLiteral(" V/div"));
    m_coaxVoltDivSpin->setAlignment(Qt::AlignRight);
    m_coaxVoltDivSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_coaxVoltDivSpin->setKeyboardTracking(false);
    auto *cvPlus = new QPushButton(QStringLiteral("+"), m_coaxBox);
    cvPlus->setStyleSheet(coaxStepCss);
    cvPlus->setCursor(Qt::PointingHandCursor);
    cvRow->addWidget(cvMinus);
    cvRow->addWidget(m_coaxVoltDivSpin, 1);
    cvRow->addWidget(cvPlus);
    coaxForm->addRow(QStringLiteral("档位"), cvRow);

    auto *coRow = new QHBoxLayout;
    coRow->setContentsMargins(0, 0, 0, 0);
    coRow->setSpacing(4);
    m_coaxOffsetSpin = new QDoubleSpinBox(m_coaxBox);
    m_coaxOffsetSpin->setObjectName(QStringLiteral("coaxOffsetSpin"));
    m_coaxOffsetSpin->setRange(-1000000.0, 1000000.0);
    m_coaxOffsetSpin->setDecimals(3);
    m_coaxOffsetSpin->setValue(0.0);
    m_coaxOffsetSpin->setSuffix(QStringLiteral(" V"));
    m_coaxOffsetSpin->setAlignment(Qt::AlignRight);
    m_coaxOffsetSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_coaxOffsetSpin->setKeyboardTracking(false);
    m_coaxOffsetZeroBtn = new QPushButton(QStringLiteral("归零"), m_coaxBox);
    m_coaxOffsetZeroBtn->setObjectName(QStringLiteral("coaxOffsetZeroBtn"));
    m_coaxOffsetZeroBtn->setCursor(Qt::PointingHandCursor);
    m_coaxOffsetZeroBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#112A31; color:#F5C970; border:1px solid #4A3D28;"
        " border-radius:3px; padding:1px 7px; font-size:11px; min-height:22px; }"
        "QPushButton:hover { border-color:#F59E0B; background:#231D14; color:#FDE68A; }"));
    coRow->addWidget(m_coaxOffsetSpin, 1);
    coRow->addWidget(m_coaxOffsetZeroBtn);
    coaxForm->addRow(QStringLiteral("偏置"), coRow);
    coaxLay->addLayout(coaxForm);
    m_coaxBox->hide();
    outerLay->addWidget(m_coaxBox);

    connect(cvMinus, &QPushButton::clicked, this, [this]() {
        const double next = AxisScaleFlyoutPopup::stepOneTwoFive(m_coaxVoltDivSpin->value(), -1, 0.001, 1000000.0);
        m_coaxVoltDivSpin->setValue(next);
    });
    connect(cvPlus, &QPushButton::clicked, this, [this]() {
        const double next = AxisScaleFlyoutPopup::stepOneTwoFive(m_coaxVoltDivSpin->value(), +1, 0.001, 1000000.0);
        m_coaxVoltDivSpin->setValue(next);
    });
    connect(m_coaxVoltDivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_syncing) emit coaxVerticalScaleChanged(v);
    });
    connect(m_coaxOffsetSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_syncing) emit coaxVerticalOffsetChanged(v);
    });
    connect(m_coaxOffsetZeroBtn, &QPushButton::clicked, this, [this]() {
        m_coaxOffsetSpin->setValue(0.0);
    });

    connect(m_allFilterBtn, &QPushButton::clicked, this, [this]() {
        m_showEnabledOnly = false;
        updateTreeFilter();
    });
    connect(m_enabledFilterBtn, &QPushButton::clicked, this, [this]() {
        m_showEnabledOnly = true;
        updateTreeFilter();
    });
    connect(m_clearAllBtn, &QPushButton::clicked, this, [this]() {
        if (m_running || !m_model) return;
        for (int ch = 0; ch < m_model->numChannels(); ++ch) {
            if (m_model->isChannelEnabled(ch)) {
                m_model->setChannelEnabled(ch, false);
                m_model->setChannelVisible(ch, false);
                emit channelEnabledToggled(ch, false);
            }
        }
        syncFromModel();
    });

    // 2. 通道卡片滚动区
    m_cardsScroll = new QScrollArea(this);
    m_cardsScroll->setObjectName(QStringLiteral("channelCardsScroll"));
    m_cardsScroll->setWidgetResizable(true);
    m_cardsScroll->setFrameShape(QFrame::NoFrame);
    m_cardsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_cardsScroll->setStyleSheet(QStringLiteral("QScrollArea#channelCardsScroll { background:transparent; }"));

    m_cardsContent = new QWidget(m_cardsScroll);
    m_cardsContent->setStyleSheet(QStringLiteral("background:transparent;"));
    m_cardsLayout = new QVBoxLayout(m_cardsContent);
    m_cardsLayout->setContentsMargins(0, 0, 5, 4);
    m_cardsLayout->setSpacing(6);
    m_cardsScroll->setWidget(m_cardsContent);
    outerLay->addWidget(m_cardsScroll, 1);

    // 隐藏镜像 QTreeWidget（保留兼容 treeWidget() 访问器与自动化测试）
    m_tree = new QTreeWidget(this);
    m_tree->setObjectName(QStringLiteral("channelListTree"));
    m_tree->setColumnCount(2);
    m_tree->setHeaderLabels({QStringLiteral("通道"), QStringLiteral("配置")});
    m_tree->setRootIsDecorated(false);
    m_tree->setUniformRowHeights(true);
    m_tree->hide();

    // 3. 嵌入式单通道参数抽屉（动态挂载到当前选中通道卡片内部）
    m_inspectorGroup = new QGroupBox(this);
    m_inspectorGroup->setObjectName(QStringLiteral("channelInspectorCard"));
    m_inspectorGroup->setStyleSheet(QStringLiteral(
        "QGroupBox#channelInspectorCard {"
        "  background:#0A111B; border:none; border-top:1px solid #1E2E42;"
        "  border-radius:0px; margin-top:0px; padding-top:4px;"
        "}"));
    auto *cardLayout = new QVBoxLayout(m_inspectorGroup);
    cardLayout->setContentsMargins(8, 8, 8, 8);
    cardLayout->setSpacing(6);

    auto *titleRow = new QHBoxLayout;
    titleRow->setSpacing(6);
    m_colorBtn = new QPushButton(m_inspectorGroup);
    m_colorBtn->setObjectName(QStringLiteral("inspectorColorBtn"));
    m_colorBtn->setFixedSize(18, 18);
    m_colorBtn->setCursor(Qt::PointingHandCursor);
    m_colorBtn->setToolTip(QStringLiteral("修改当前通道波形颜色"));
    m_chLabel = new QLabel(QStringLiteral("CH0"), m_inspectorGroup);
    m_chLabel->setObjectName(QStringLiteral("inspectorChLabel"));
    m_chLabel->setStyleSheet(QStringLiteral("font-weight:bold; color:#E5F8FF; min-width:28px;"));
    m_aliasEdit = new QLineEdit(m_inspectorGroup);
    m_aliasEdit->setObjectName(QStringLiteral("inspectorAliasEdit"));
    m_aliasEdit->setPlaceholderText(QStringLiteral("通道别名 (如 母线电压)"));
    m_aliasEdit->setMaxLength(20);
    m_aliasEdit->setMinimumWidth(60);
    m_aliasEdit->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    titleRow->addWidget(m_colorBtn);
    titleRow->addWidget(m_chLabel);
    titleRow->addWidget(m_aliasEdit, 1);
    cardLayout->addLayout(titleRow);

    auto *form = new QFormLayout;
    form->setContentsMargins(0, 0, 0, 0);
    form->setVerticalSpacing(5);
    form->setHorizontalSpacing(6);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    m_rangeCombo = new QComboBox(m_inspectorGroup);
    m_rangeCombo->setObjectName(QStringLiteral("inspectorRangeCombo"));
    m_rangeCombo->setMinimumWidth(72);
    m_rangeCombo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    form->addRow(QStringLiteral("量程"), m_rangeCombo);

    auto *cplWrap = new QWidget(m_inspectorGroup);
    auto *cplLayout = new QHBoxLayout(cplWrap);
    cplLayout->setContentsMargins(0, 0, 0, 0);
    cplLayout->setSpacing(0);
    auto *cplGroup = new QButtonGroup(cplWrap);
    static const char *kCplNames[] = {"DC", "AC", "GND"};
    static const char *kCplObjNames[] = {"couplingBtnDC", "couplingBtnAC", "couplingBtnGND"};
    for (int i = 0; i < 3; ++i) {
        auto *btn = new QPushButton(QString::fromLatin1(kCplNames[i]), cplWrap);
        btn->setObjectName(QString::fromLatin1(kCplObjNames[i]));
        btn->setCheckable(true);
        btn->setMinimumHeight(24);
        btn->setStyleSheet(segBtnCss(i, 3));
        cplGroup->addButton(btn, i);
        cplLayout->addWidget(btn, 1);
        m_couplingBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (m_syncing || !m_model) return;
            const auto c = static_cast<CouplingMode>(i);
            m_model->setChannelCoupling(m_selectedCh, c);
            syncChannelRow(m_selectedCh);
            emit channelCouplingChanged(m_selectedCh, c);
        });
    }
    m_couplingBtns[0]->setChecked(true);
    form->addRow(QStringLiteral("耦合"), cplWrap);

    m_impLabel = new QLabel(QStringLiteral("阻抗"), m_inspectorGroup);
    m_impRow = new QWidget(m_inspectorGroup);
    m_impRow->setObjectName(QStringLiteral("impedanceRowWidget"));
    auto *impLayout = new QHBoxLayout(m_impRow);
    impLayout->setContentsMargins(0, 0, 0, 0);
    impLayout->setSpacing(0);
    auto *impGroup = new QButtonGroup(m_impRow);
    static const char *kImpNames[] = {"1 MΩ", "50 Ω"};
    static const char *kImpObjNames[] = {"impBtn1M", "impBtn50"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kImpNames[i]), m_impRow);
        btn->setObjectName(QString::fromLatin1(kImpObjNames[i]));
        btn->setCheckable(true);
        btn->setMinimumHeight(24);
        btn->setStyleSheet(segBtnCss(i, 2));
        if (i == 1)
            btn->setToolTip(QStringLiteral("50Ω 端接仅支持 DC/GND 耦合与 ±2.5V 及以下量程"));
        impGroup->addButton(btn, i);
        impLayout->addWidget(btn, 1);
        m_impBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (m_syncing || !m_model || m_running) {
                syncInspectorFromChannel();
                return;
            }
            const bool imp50 = (i == 1);
            m_model->setChannelImp50Ohm(m_selectedCh, imp50);
            if (imp50) enforce50OhmInterlock(m_selectedCh, true);
            syncInspectorFromChannel();
            syncChannelRow(m_selectedCh);
            emit channelImpedanceChanged(m_selectedCh, imp50);
        });
    }
    m_impBtns[0]->setChecked(true);
    form->addRow(m_impLabel, m_impRow);
    updateImpedanceRowVisibility();

    auto *probeRow = new QWidget(m_inspectorGroup);
    auto *probeLayout = new QHBoxLayout(probeRow);
    probeLayout->setContentsMargins(0, 0, 0, 0);
    probeLayout->setSpacing(4);
    m_probeCombo = new QComboBox(probeRow);
    m_probeCombo->setObjectName(QStringLiteral("inspectorProbeCombo"));
    m_probeCombo->setEditable(true);
    m_probeCombo->setInsertPolicy(QComboBox::NoInsert);
    m_probeCombo->setMinimumWidth(56);
    m_probeCombo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    static const double kProbePresets[] = {
        0.1, 0.5, 1.0, 2.0, 5.0, 10.0, 20.0, 50.0, 100.0, 200.0, 500.0, 1000.0
    };
    for (double factor : kProbePresets)
        m_probeCombo->addItem(QStringLiteral("%1×").arg(factor, 0, 'g', 6), factor);
    m_probeCombo->setCurrentIndex(2);
    m_probeCombo->setToolTip(QStringLiteral(
        "探头/传感器换算倍率（0.0001 ~ 100000），物理显示值 = 引脚电压 × 探头倍率"));
    if (QLineEdit *pe = m_probeCombo->lineEdit())
        pe->setPlaceholderText(QStringLiteral("1×"));

    m_unitCombo = new QComboBox(probeRow);
    m_unitCombo->setObjectName(QStringLiteral("inspectorUnitCombo"));
    m_unitCombo->setEditable(true);
    m_unitCombo->setInsertPolicy(QComboBox::NoInsert);
    m_unitCombo->setFixedWidth(56);
    static const char *kUnitPresets[] = {"V", "A", "mV", "mA", "W", "Pa", "g", "°C"};
    for (const char *u : kUnitPresets)
        m_unitCombo->addItem(QString::fromUtf8(u));
    m_unitCombo->setCurrentIndex(0);
    if (QLineEdit *ue = m_unitCombo->lineEdit())
        ue->setMaxLength(6);

    probeLayout->addWidget(m_probeCombo, 1);
    probeLayout->addWidget(m_unitCombo);
    form->addRow(QStringLiteral("探头"), probeRow);

    m_voltDivSpin = new Scale125SpinBox(m_inspectorGroup);
    m_voltDivSpin->setObjectName(QStringLiteral("inspectorVoltDivSpin"));
    m_voltDivSpin->setRange(0.001, 1000000.0);
    m_voltDivSpin->setDecimals(3);
    m_voltDivSpin->setSuffix(QStringLiteral(" V/div"));
    m_voltDivSpin->setKeyboardTracking(false);
    m_voltDivSpin->setMinimumWidth(80);
    m_voltDivSpin->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    form->addRow(QStringLiteral("档位"), m_voltDivSpin);

    auto *offRow = new QWidget(m_inspectorGroup);
    auto *offLayout = new QHBoxLayout(offRow);
    offLayout->setContentsMargins(0, 0, 0, 0);
    offLayout->setSpacing(4);
    m_offsetSpin = new QDoubleSpinBox(offRow);
    m_offsetSpin->setObjectName(QStringLiteral("inspectorOffsetSpin"));
    m_offsetSpin->setRange(-1e7, 1e7);
    m_offsetSpin->setDecimals(3);
    m_offsetSpin->setSingleStep(0.1);
    m_offsetSpin->setSuffix(QStringLiteral(" V"));
    m_offsetSpin->setKeyboardTracking(false);
    m_offsetSpin->setMinimumWidth(72);
    m_offsetSpin->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_offsetZeroBtn = new QPushButton(QStringLiteral("归零"), offRow);
    m_offsetZeroBtn->setObjectName(QStringLiteral("inspectorOffsetZeroBtn"));
    m_offsetZeroBtn->setFixedWidth(40);
    m_offsetZeroBtn->setMinimumHeight(24);
    offLayout->addWidget(m_offsetSpin, 1);
    offLayout->addWidget(m_offsetZeroBtn);
    form->addRow(QStringLiteral("偏置"), offRow);

    m_invertCheck = new QCheckBox(QStringLiteral("通道反相"), m_inspectorGroup);
    m_invertCheck->setObjectName(QStringLiteral("inspectorInvertCheck"));
    form->addRow(QString(), m_invertCheck);
    cardLayout->addLayout(form);
    m_inspectorGroup->hide();

    // 镜像树信号（兼容外部测试直接操作 treeWidget()->topLevelItem(ch)）
    connect(m_tree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *cur, QTreeWidgetItem *) {
        if (!cur || m_syncing) return;
        bool ok = false;
        const int ch = cur->data(0, Qt::UserRole).toInt(&ok);
        if (!ok || ch < 0 || ch >= m_model->numChannels()) return;
        if (m_selectedCh != ch) {
            setSelectedChannel(ch);
            emit channelSelected(ch);
        }
    });

    connect(m_tree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int column) {
        if (!item || column != 0 || m_syncing || !m_model) return;
        bool ok = false;
        const int ch = item->data(0, Qt::UserRole).toInt(&ok);
        if (!ok || ch < 0 || ch >= m_model->numChannels()) return;
        const bool checked = (item->checkState(0) == Qt::Checked);
        if (checked == m_model->isChannelEnabled(ch)) return;
        m_selectedCh = ch;
        attachInspectorToCard(ch, m_inspectorExpanded);
        syncInspectorFromChannel();
        emit channelEnabledToggled(ch, checked);
        syncChannelRow(ch);
        updateTreeFilter();
    });

    // 抽屉控件信号
    connect(m_colorBtn, &QPushButton::clicked, this, [this]() {
        if (!m_model) return;
        const QColor oldCol = m_model->channel(m_selectedCh).color;
        const QColor newCol = QColorDialog::getColor(oldCol, this, QStringLiteral("选择 CH%1 颜色").arg(m_selectedCh));
        if (newCol.isValid()) {
            m_model->setChannelColor(m_selectedCh, newCol);
            syncChannelRow(m_selectedCh);
            syncInspectorFromChannel();
        }
    });

    connect(m_aliasEdit, &QLineEdit::editingFinished, this, [this]() {
        if (m_syncing || !m_model) return;
        m_model->setChannelAlias(m_selectedCh, m_aliasEdit->text().trimmed());
        syncChannelRow(m_selectedCh);
        emit channelFrontendChanged(m_selectedCh);
    });

    connect(m_rangeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_syncing || index < 0 || !m_model) return;
        if (m_running) {
            syncInspectorFromChannel();
            return;
        }
        const double r = m_rangeCombo->itemData(index).toDouble();
        m_model->channelWritable(m_selectedCh).configuredRangeV = r;
        syncChannelRow(m_selectedCh);
        emit channelRangeChanged(m_selectedCh, r);
    });

    connect(m_voltDivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (m_syncing || !m_model) return;
        m_model->setChannelDisplayScale(m_selectedCh, v);
        updateCardVisual(m_selectedCh);
        emit channelDisplayVerticalChanged(m_selectedCh, v, m_model->channel(m_selectedCh).displayOffsetV);
    });

    connect(m_offsetSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double off) {
        if (m_syncing || !m_model) return;
        m_model->setChannelDisplayOffset(m_selectedCh, off);
        updateCardVisual(m_selectedCh);
        emit channelDisplayVerticalChanged(m_selectedCh, m_model->channel(m_selectedCh).displayVoltPerDiv, off);
    });

    connect(m_offsetZeroBtn, &QPushButton::clicked, this, [this]() {
        m_offsetSpin->setValue(0.0);
    });

    connect(m_invertCheck, &QCheckBox::toggled, this, [this](bool inv) {
        if (m_syncing || !m_model) return;
        m_model->setChannelInverted(m_selectedCh, inv);
        syncChannelRow(m_selectedCh);
        emit channelFrontendChanged(m_selectedCh);
    });

    connect(m_probeCombo, QOverload<int>::of(&QComboBox::activated), this, [this](int) {
        applyProbeFromUi();
    });
    if (QLineEdit *pe = m_probeCombo->lineEdit()) {
        connect(pe, &QLineEdit::editingFinished, this, [this]() {
            applyProbeFromUi();
        });
    }
    connect(m_unitCombo, QOverload<int>::of(&QComboBox::activated), this, [this](int) {
        applyProbeFromUi();
    });
    if (QLineEdit *ue = m_unitCombo->lineEdit()) {
        connect(ue, &QLineEdit::editingFinished, this, [this]() {
            applyProbeFromUi();
        });
    }

    populateRangeChoices();
    rebuildTreeRows();
    rebuildCards();
    syncInspectorFromChannel();
}

QIcon ChannelSidebarWidget::colorSwatch(const QColor &color) const
{
    return ScopeIcons::colorSwatch(color, 12);
}

QString ChannelSidebarWidget::channelSummaryText(int ch) const
{
    const auto &cd = m_model->channel(ch);
    if (!cd.enabled) return QStringLiteral("已关闭");
    static const char *kCpl[] = {"DC", "AC", "GND"};
    QString s = QStringLiteral("±%1V · %2")
        .arg(cd.configuredRangeV, 0, 'g', 4)
        .arg(QString::fromLatin1(kCpl[qBound(0, static_cast<int>(cd.coupling), 2)]));
    if (m_supports50Ohm)
        s += cd.imp50Ohm ? QStringLiteral(" · 50Ω") : QStringLiteral(" · 1MΩ");
    const bool nonUnitProbe = std::fabs(cd.probe - 1.0) > 1e-6;
    const bool customUnit = !cd.unit.isEmpty() && cd.unit != QStringLiteral("V");
    if (nonUnitProbe && customUnit)
        s += QStringLiteral(" · %1×(%2)").arg(cd.probe, 0, 'g', 4).arg(cd.unit);
    else if (nonUnitProbe)
        s += QStringLiteral(" · %1×").arg(cd.probe, 0, 'g', 4);
    else if (customUnit)
        s += QStringLiteral(" · %1").arg(cd.unit);
    if (cd.inverted) s += QStringLiteral(" · 反");
    return s;
}

QVector<ChannelSidebarWidget::RangeChoice> ChannelSidebarWidget::currentRangeChoices(bool filter50Ohm) const
{
    QVector<RangeChoice> list;
    if (m_hasBoardCaps && m_boardCaps.range_count > 0) {
        const int n = qMin<int>(m_boardCaps.range_count, int(FRAME_MAX_BOARD_RANGES));
        for (int i = 0; i < n; ++i) {
            const auto &rd = m_boardCaps.ranges[i];
            const bool allow50 = (rd.flags & FRAME_RANGE_FLAG_ALLOW_50OHM) != 0;
            if (filter50Ohm && !allow50) continue;
            RangeChoice rc;
            rc.nominalV = double(rd.nominal_uv) / 1e6;
            rc.rangeCode = rd.range_code;
            rc.allow50Ohm = allow50;
            list.append(rc);
        }
        if (!list.isEmpty()) return list;
    }
    const QVector<RangeOption> legacy = allowedRanges(m_cardRange, m_rangeMask);
    for (const auto &opt : legacy) {
        RangeChoice rc;
        rc.nominalV = opt.nominal;
        rc.rangeCode = 0;
        rc.allow50Ohm = true;
        list.append(rc);
    }
    return list;
}

void ChannelSidebarWidget::populateRangeChoices(bool filter50Ohm)
{
    const QSignalBlocker block(m_rangeCombo);
    const QVector<RangeChoice> list = currentRangeChoices(filter50Ohm);
    m_rangeCombo->clear();
    for (const auto &opt : list)
        m_rangeCombo->addItem(QStringLiteral("±%1 V").arg(opt.nominalV, 0, 'g', 4), opt.nominalV);
}

void ChannelSidebarWidget::updateImpedanceRowVisibility()
{
    if (m_impLabel) m_impLabel->setVisible(m_supports50Ohm);
    if (m_impRow) m_impRow->setVisible(m_supports50Ohm);
}

void ChannelSidebarWidget::enforce50OhmInterlock(int ch, bool emitSignals)
{
    if (!m_model || !m_supports50Ohm || ch < 0 || ch >= m_model->numChannels()) return;
    auto &cd = m_model->channelWritable(ch);
    if (!cd.imp50Ohm) return;
    if (cd.coupling == CouplingMode::AC) {
        m_model->setChannelCoupling(ch, CouplingMode::DC);
        if (emitSignals) emit channelCouplingChanged(ch, CouplingMode::DC);
    }
    const QVector<RangeChoice> allowed = currentRangeChoices(true);
    if (allowed.isEmpty()) return;
    bool ok = false;
    double maxAllowedV = allowed.first().nominalV;
    for (const auto &rc : allowed) {
        if (rc.nominalV > maxAllowedV) maxAllowedV = rc.nominalV;
        if (std::fabs(cd.configuredRangeV - rc.nominalV) < rc.nominalV * 0.01)
            ok = true;
    }
    if (!ok) {
        cd.configuredRangeV = maxAllowedV;
        if (emitSignals) emit channelRangeChanged(ch, maxAllowedV);
    }
}

void ChannelSidebarWidget::rebuildTreeRows()
{
    if (!m_model) return;
    m_syncing = true;
    m_tree->clear();
    const int count = qBound(1, m_deviceChannelCount, m_model->numChannels());
    for (int ch = 0; ch < count; ++ch) {
        auto *item = new QTreeWidgetItem(m_tree);
        item->setData(0, Qt::UserRole, ch);
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        const auto &cd = m_model->channel(ch);
        item->setText(0, cd.displayName(ch));
        item->setIcon(0, colorSwatch(cd.color));
        item->setCheckState(0, cd.enabled ? Qt::Checked : Qt::Unchecked);
        item->setText(1, channelSummaryText(ch));
    }
    if (m_selectedCh >= count) m_selectedCh = 0;
    if (m_selectedCh >= 0 && m_selectedCh < m_tree->topLevelItemCount())
        m_tree->setCurrentItem(m_tree->topLevelItem(m_selectedCh));
    m_syncing = false;
}

void ChannelSidebarWidget::rebuildCards()
{
    if (!m_model || !m_cardsLayout) return;

    // 关键：先将复用的 m_inspectorGroup 脱离旧卡片，避免随旧卡片被销毁
    if (m_inspectorGroup) {
        m_inspectorGroup->hide();
        m_inspectorGroup->setParent(this);
    }

    while (QLayoutItem *it = m_cardsLayout->takeAt(0)) {
        if (QWidget *w = it->widget()) {
            w->hide();
            w->setParent(nullptr);
            w->deleteLater();
        }
        delete it;
    }
    m_cards.clear();
    m_groups.clear();

    const int count = qBound(1, m_deviceChannelCount, m_model->numChannels());
    const bool useGroups = (count > 8);
    m_cards.resize(count);

    auto buildCard = [&](int ch, QWidget *parentWidget, QVBoxLayout *targetLay) {
        ChannelCardUi ui;
        ui.ch = ch;
        ui.card = new QFrame(parentWidget);
        ui.card->setObjectName(QStringLiteral("channelCard_%1").arg(ch));
        auto *cardLay = new QVBoxLayout(ui.card);
        cardLay->setContentsMargins(0, 0, 0, 0);
        cardLay->setSpacing(0);

        ui.header = new ClickableCardHeader([this, ch]() {
            const bool same = (m_selectedCh == ch);
            m_selectedCh = ch;
            m_inspectorExpanded = same ? !m_inspectorExpanded : true;
            if (ch < m_tree->topLevelItemCount()) {
                const QSignalBlocker blk(m_tree);
                m_tree->setCurrentItem(m_tree->topLevelItem(ch));
            }
            attachInspectorToCard(ch, m_inspectorExpanded);
            syncInspectorFromChannel();
            emit channelSelected(ch);
        }, ui.card);
        ui.header->setMinimumHeight(46);
        auto *hLay = new QHBoxLayout(ui.header);
        hLay->setContentsMargins(8, 6, 8, 6);
        hLay->setSpacing(8);

        ui.colorStripe = new QFrame(ui.header);
        ui.colorStripe->setFixedSize(4, 30);
        hLay->addWidget(ui.colorStripe);

        auto *leftCol = new QVBoxLayout;
        leftCol->setContentsMargins(0, 0, 0, 0);
        leftCol->setSpacing(1);
        auto *topNameRow = new QHBoxLayout;
        topNameRow->setContentsMargins(0, 0, 0, 0);
        topNameRow->setSpacing(5);
        ui.nameLbl = new QLabel(QStringLiteral("CH%1").arg(ch), ui.header);
        ui.nameLbl->setStyleSheet(QStringLiteral("font-weight:bold; font-size:12px; background:transparent;"));
        ui.aliasLbl = new QLabel(ui.header);
        ui.aliasLbl->setMinimumWidth(0);
        ui.aliasLbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        ui.aliasLbl->setStyleSheet(QStringLiteral("color:#8A9FB5; font-size:11px; background:transparent;"));
        ui.scaleLbl = new QLabel(ui.header);
        ui.scaleLbl->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        ui.scaleLbl->setStyleSheet(QStringLiteral(
            "font-family:\"Consolas\", monospace; font-size:11px; font-weight:bold; color:#E2ECF7; background:transparent;"));
        topNameRow->addWidget(ui.nameLbl, 0);
        topNameRow->addWidget(ui.aliasLbl, 1);
        topNameRow->addWidget(ui.scaleLbl, 0);
        leftCol->addLayout(topNameRow);

        ui.metaLbl = new QLabel(ui.header);
        ui.metaLbl->setMinimumWidth(0);
        ui.metaLbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        ui.metaLbl->setStyleSheet(QStringLiteral(
            "font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:10px; color:#7E95AE; background:transparent;"));
        leftCol->addWidget(ui.metaLbl);
        hLay->addLayout(leftCol, 1);

        auto *sw = new ChannelToggleSwitch(m_model->channel(ch).color, ui.header);
        sw->setObjectName(QStringLiteral("channelToggle_%1").arg(ch));
        sw->setToolTip(QStringLiteral("开启/关闭 CH%1 采集与显示").arg(ch));
        connect(sw, &QAbstractButton::clicked, this, [this, ch, sw]() {
            if (m_syncing || !m_model) return;
            const bool checked = sw->isChecked();
            m_selectedCh = ch;
            if (ch < m_tree->topLevelItemCount()) {
                const QSignalBlocker blk(m_tree);
                m_tree->topLevelItem(ch)->setCheckState(0, checked ? Qt::Checked : Qt::Unchecked);
                m_tree->setCurrentItem(m_tree->topLevelItem(ch));
            }
            attachInspectorToCard(ch, m_inspectorExpanded);
            syncInspectorFromChannel();
            emit channelEnabledToggled(ch, checked);
            syncChannelRow(ch);
            updateTreeFilter();
        });
        ui.toggleBtn = sw;
        hLay->addWidget(ui.toggleBtn, 0, Qt::AlignVCenter);

        cardLay->addWidget(ui.header);

        ui.drawerHost = new QWidget(ui.card);
        ui.drawerLay = new QVBoxLayout(ui.drawerHost);
        ui.drawerLay->setContentsMargins(0, 0, 0, 0);
        ui.drawerLay->setSpacing(0);
        ui.drawerHost->hide();
        cardLay->addWidget(ui.drawerHost);

        m_cards[ch] = ui;
        targetLay->addWidget(ui.card);
        updateCardVisual(ch);
    };

    if (useGroups) {
        const int groupCount = (count + 7) / 8;
        m_groups.reserve(groupCount);
        for (int g = 0; g < groupCount; ++g) {
            GroupSectionUi sec;
            sec.startCh = g * 8;
            sec.endCh = qMin(count - 1, sec.startCh + 7);
            sec.expanded = (g == 0);

            sec.wrap = new QFrame(m_cardsContent);
            sec.wrap->setStyleSheet(QStringLiteral(
                "QFrame { background:#0B111B; border:1px solid #1C293B; border-radius:6px; }"));
            auto *secLay = new QVBoxLayout(sec.wrap);
            secLay->setContentsMargins(4, 4, 4, 4);
            secLay->setSpacing(4);

            auto *hdrRow = new QHBoxLayout;
            hdrRow->setContentsMargins(2, 0, 2, 0);
            hdrRow->setSpacing(4);
            sec.headerBtn = new QPushButton(
                QStringLiteral("%1 CH%2–CH%3")
                    .arg(sec.expanded ? QStringLiteral("▾") : QStringLiteral("▸"))
                    .arg(sec.startCh).arg(sec.endCh),
                sec.wrap);
            sec.headerBtn->setFlat(true);
            sec.headerBtn->setCursor(Qt::PointingHandCursor);
            sec.headerBtn->setStyleSheet(QStringLiteral(
                "QPushButton { background:transparent; border:none; color:#CBD5E1;"
                " font-weight:bold; font-size:11px; text-align:left; padding:2px 4px; }"
                "QPushButton:hover { color:#38BDF8; }"));

            sec.countLbl = new QLabel(sec.wrap);
            sec.countLbl->setStyleSheet(QStringLiteral(
                "color:#6E859E; font-family:\"Consolas\", monospace; font-size:10px; border:none; background:transparent;"));

            auto makeMini = [&](const QString &txt) {
                auto *b = new QPushButton(txt, sec.wrap);
                b->setFixedHeight(20);
                b->setStyleSheet(QStringLiteral(
                    "QPushButton { background:#111B29; color:#8FA6BE; border:1px solid #24354A;"
                    " border-radius:3px; padding:0 5px; min-height:0px; min-width:0px; font-size:10px; }"
                    "QPushButton:hover:enabled { border-color:#38BDF8; color:#E2F1FC; }"
                    "QPushButton:disabled { color:#465568; border-color:#1A2433; }"));
                return b;
            };
            sec.allOnBtn = makeMini(QStringLiteral("全开"));
            sec.allOffBtn = makeMini(QStringLiteral("全关"));

            hdrRow->addWidget(sec.headerBtn, 1);
            hdrRow->addWidget(sec.countLbl, 0);
            hdrRow->addWidget(sec.allOnBtn, 0);
            hdrRow->addWidget(sec.allOffBtn, 0);
            secLay->addLayout(hdrRow);

            sec.body = new QWidget(sec.wrap);
            sec.body->setStyleSheet(QStringLiteral("background:transparent; border:none;"));
            sec.bodyLay = new QVBoxLayout(sec.body);
            sec.bodyLay->setContentsMargins(0, 2, 0, 0);
            sec.bodyLay->setSpacing(5);
            for (int ch = sec.startCh; ch <= sec.endCh; ++ch)
                buildCard(ch, sec.body, sec.bodyLay);
            sec.body->setVisible(sec.expanded);
            secLay->addWidget(sec.body);

            m_cardsLayout->addWidget(sec.wrap);
            const int gIdx = m_groups.size();
            m_groups.append(sec);

            connect(sec.headerBtn, &QPushButton::clicked, this, [this, gIdx]() {
                if (gIdx < 0 || gIdx >= m_groups.size()) return;
                auto &s = m_groups[gIdx];
                s.expanded = !s.expanded;
                s.body->setVisible(s.expanded);
                s.headerBtn->setText(QStringLiteral("%1 CH%2–CH%3")
                    .arg(s.expanded ? QStringLiteral("▾") : QStringLiteral("▸"))
                    .arg(s.startCh).arg(s.endCh));
            });
            auto toggleGroup = [this, gIdx](bool enable) {
                if (m_running || !m_model || gIdx < 0 || gIdx >= m_groups.size()) return;
                const auto &s = m_groups[gIdx];
                for (int ch = s.startCh; ch <= s.endCh; ++ch) {
                    if (m_model->isChannelEnabled(ch) != enable) {
                        m_model->setChannelEnabled(ch, enable);
                        m_model->setChannelVisible(ch, enable);
                        emit channelEnabledToggled(ch, enable);
                    }
                }
                syncFromModel();
            };
            connect(sec.allOnBtn, &QPushButton::clicked, this, [toggleGroup]() { toggleGroup(true); });
            connect(sec.allOffBtn, &QPushButton::clicked, this, [toggleGroup]() { toggleGroup(false); });
        }
    } else {
        for (int ch = 0; ch < count; ++ch)
            buildCard(ch, m_cardsContent, m_cardsLayout);
    }

    m_cardsLayout->addStretch(1);

    if (m_selectedCh >= count) m_selectedCh = 0;
    attachInspectorToCard(m_selectedCh, m_inspectorExpanded);
    updateTreeFilter();
}

void ChannelSidebarWidget::attachInspectorToCard(int ch, bool expand)
{
    if (!m_inspectorGroup) return;
    for (int i = 0; i < m_cards.size(); ++i) {
        if (m_cards[i].drawerHost)
            m_cards[i].drawerHost->hide();
    }
    if (ch >= 0 && ch < m_cards.size()) {
        // 确保所属分组展开
        for (auto &sec : m_groups) {
            if (ch >= sec.startCh && ch <= sec.endCh && !sec.expanded) {
                sec.expanded = true;
                sec.body->setVisible(true);
                sec.headerBtn->setText(QStringLiteral("▾ CH%1–CH%2").arg(sec.startCh).arg(sec.endCh));
            }
        }
        auto &ui = m_cards[ch];
        if (m_inspectorGroup->parentWidget() != ui.drawerHost) {
            m_inspectorGroup->setParent(ui.drawerHost);
            ui.drawerLay->addWidget(m_inspectorGroup);
        }
        m_inspectorGroup->setVisible(expand);
        ui.drawerHost->setVisible(expand);
    } else {
        m_inspectorGroup->hide();
    }
    for (int i = 0; i < m_cards.size(); ++i)
        updateCardVisual(i);
}

void ChannelSidebarWidget::updateCardVisual(int ch)
{
    if (!m_model || ch < 0 || ch >= m_cards.size()) return;
    const auto &cd = m_model->channel(ch);
    auto &ui = m_cards[ch];
    if (!ui.card) return;

    const bool sel = (ch == m_selectedCh);
    const QColor col = cd.color;
    const QRgb colRgba = col.rgba();
    const bool styleDirty = !ui.styleInit || ui.lastEnabled != cd.enabled ||
                            ui.lastSelected != sel || ui.lastColorRgba != colRgba;
    if (styleDirty) {
        const QColor dimCol = col.darker(240);
        ui.colorStripe->setStyleSheet(QStringLiteral(
            "background:%1; border-radius:2px; border:none;")
            .arg(cd.enabled ? col.name() : dimCol.name()));

        const QString borderCol = sel ? col.name() : (cd.enabled ? QStringLiteral("#25364C") : QStringLiteral("#182230"));
        const QString bgCol = sel ? QStringLiteral("#101C2B") : (cd.enabled ? QStringLiteral("#0F1824") : QStringLiteral("#0B111A"));
        ui.card->setStyleSheet(QStringLiteral(
            "QFrame#channelCard_%1 { background:%2; border:1px solid %3; border-radius:6px; }")
            .arg(ch).arg(bgCol, borderCol));

        ui.nameLbl->setStyleSheet(QStringLiteral(
            "font-weight:bold; font-size:12px; color:%1; background:transparent;")
            .arg(cd.enabled ? col.name() : QStringLiteral("#64748B")));

        ui.scaleLbl->setStyleSheet(QStringLiteral(
            "font-family:\"Consolas\", monospace; font-size:11px; font-weight:bold; color:%1; background:transparent;")
            .arg(cd.enabled ? QStringLiteral("#E2ECF7") : QStringLiteral("#4B5B6E")));

        ui.metaLbl->setStyleSheet(QStringLiteral(
            "font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:10px; color:%1; background:transparent;")
            .arg(cd.enabled ? QStringLiteral("#84A4C0") : QStringLiteral("#4B5B6E")));

        ui.styleInit = true;
        ui.lastEnabled = cd.enabled;
        ui.lastSelected = sel;
        ui.lastColorRgba = colRgba;
    }

    const QString aliasTrim = cd.alias.trimmed();
    if (ui.aliasLbl->text() != aliasTrim) ui.aliasLbl->setText(aliasTrim);
    const bool showAlias = !aliasTrim.isEmpty();
    if (!ui.aliasLbl->isHidden() != showAlias) ui.aliasLbl->setVisible(showAlias);

    const QString unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
    const QString scaleText = cd.enabled
        ? QStringLiteral("%1/div").arg(ScopeDsp::formatSiValue(cd.displayVoltPerDiv, unit, 3))
        : QStringLiteral("OFF");
    if (ui.scaleLbl->text() != scaleText) ui.scaleLbl->setText(scaleText);

    const QString metaText = channelSummaryText(ch);
    if (ui.metaLbl->text() != metaText) ui.metaLbl->setText(metaText);

    if (auto *sw = dynamic_cast<ChannelToggleSwitch *>(ui.toggleBtn)) {
        const QSignalBlocker blk(sw);
        sw->setAccent(col);
        sw->setChecked(cd.enabled);
    }
}

void ChannelSidebarWidget::syncChannelRow(int ch)
{
    if (!m_model) return;
    if (ch >= 0 && ch < m_tree->topLevelItemCount()) {
        QTreeWidgetItem *item = m_tree->topLevelItem(ch);
        const auto &cd = m_model->channel(ch);
        const QSignalBlocker block(m_tree);
        item->setText(0, cd.displayName(ch));
        item->setIcon(0, colorSwatch(cd.color));
        item->setCheckState(0, cd.enabled ? Qt::Checked : Qt::Unchecked);
        item->setText(1, channelSummaryText(ch));
        item->setForeground(1, cd.enabled ? QColor("#8CC4DC") : QColor("#66758A"));
    }
    updateCardVisual(ch);
    updateFilterCounts();
}

void ChannelSidebarWidget::updateFilterCounts()
{
    if (!m_model) return;
    const int count = qBound(1, m_deviceChannelCount, m_model->numChannels());
    int enabledTotal = 0;
    for (int ch = 0; ch < count; ++ch)
        if (m_model->isChannelEnabled(ch)) ++enabledTotal;
    if (m_allFilterBtn)
        m_allFilterBtn->setText(QStringLiteral("全部 %1 路").arg(count));
    if (m_enabledFilterBtn)
        m_enabledFilterBtn->setText(QStringLiteral("已启用 (%1)").arg(enabledTotal));

    for (auto &sec : m_groups) {
        int en = 0;
        const int n = sec.endCh - sec.startCh + 1;
        for (int ch = sec.startCh; ch <= sec.endCh; ++ch)
            if (m_model->isChannelEnabled(ch)) ++en;
        sec.countLbl->setText(QStringLiteral("%1/%2").arg(en).arg(n));
    }
}

void ChannelSidebarWidget::updateTreeFilter()
{
    if (!m_model) return;
    for (int ch = 0; ch < m_tree->topLevelItemCount(); ++ch) {
        QTreeWidgetItem *item = m_tree->topLevelItem(ch);
        const bool hideRow = m_showEnabledOnly && !m_model->isChannelEnabled(ch);
        item->setHidden(hideRow);
        if (ch < m_cards.size() && m_cards[ch].card)
            m_cards[ch].card->setVisible(!hideRow);
    }
    for (auto &sec : m_groups) {
        int visInGroup = 0;
        for (int ch = sec.startCh; ch <= sec.endCh && ch < m_cards.size(); ++ch) {
            if (m_cards[ch].card && !m_cards[ch].card->isHidden()) ++visInGroup;
        }
        sec.wrap->setVisible(!m_showEnabledOnly || visInGroup > 0);
        if (m_showEnabledOnly && visInGroup > 0 && !sec.expanded) {
            sec.expanded = true;
            sec.body->setVisible(true);
            sec.headerBtn->setText(QStringLiteral("▾ CH%1–CH%2").arg(sec.startCh).arg(sec.endCh));
        }
    }
    updateFilterCounts();
}

void ChannelSidebarWidget::syncInspectorFromChannel()
{
    if (!m_model || m_selectedCh < 0 || m_selectedCh >= m_model->numChannels()) return;
    const auto &cd = m_model->channel(m_selectedCh);
    m_syncing = true;

    m_chLabel->setText(QStringLiteral("CH%1").arg(m_selectedCh));
    m_chLabel->setStyleSheet(QStringLiteral("font-weight:bold; color:%1; min-width:30px;").arg(cd.color.name()));
    m_colorBtn->setStyleSheet(QStringLiteral("background-color:%1; border:1px solid #64748B; border-radius:4px;")
                                  .arg(cd.color.name()));
    if (!m_aliasEdit->hasFocus() && m_aliasEdit->text() != cd.alias)
        m_aliasEdit->setText(cd.alias);

    const bool is50 = m_supports50Ohm && cd.imp50Ohm;
    populateRangeChoices(is50);
    int rIdx = -1;
    for (int i = 0; i < m_rangeCombo->count(); ++i) {
        const double v = m_rangeCombo->itemData(i).toDouble();
        if (std::fabs(v - cd.configuredRangeV) < qMax(1e-6, v * 0.01)) {
            rIdx = i;
            break;
        }
    }
    if (rIdx < 0) rIdx = m_rangeCombo->findData(5.0);
    if (rIdx < 0 && m_rangeCombo->count() > 0) rIdx = m_rangeCombo->count() - 1;
    if (rIdx >= 0) m_rangeCombo->setCurrentIndex(rIdx);
    m_rangeCombo->setEnabled(!m_running);
    m_rangeCombo->setToolTip(m_running
        ? QStringLiteral("运行中锁定输入量程，请先停止采集再修改")
        : (is50 ? QStringLiteral("50Ω 端接仅支持 DC/GND 耦合与 ±2.5V 及以下量程")
                : QStringLiteral("通道输入量程，单位 V")));

    const int cplIdx = qBound(0, static_cast<int>(cd.coupling), 2);
    if (m_couplingBtns[cplIdx]) m_couplingBtns[cplIdx]->setChecked(true);
    if (m_couplingBtns[1]) {
        m_couplingBtns[1]->setEnabled(!is50);
        m_couplingBtns[1]->setToolTip(is50
            ? QStringLiteral("50Ω 端接仅支持 DC/GND 耦合与 ±2.5V 及以下量程")
            : QStringLiteral("交流耦合 (AC)"));
    }
    if (m_impBtns[0] && m_impBtns[1]) {
        m_impBtns[is50 ? 1 : 0]->setChecked(true);
        m_impBtns[0]->setEnabled(!m_running);
        m_impBtns[1]->setEnabled(!m_running);
    }
    const QString unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
    if (m_probeCombo && !m_probeCombo->hasFocus() &&
        (!m_probeCombo->lineEdit() || !m_probeCombo->lineEdit()->hasFocus())) {
        const QSignalBlocker pb(m_probeCombo);
        int matchIdx = -1;
        for (int i = 0; i < m_probeCombo->count(); ++i) {
            const double pv = m_probeCombo->itemData(i).toDouble();
            if (pv > 0.0 && std::fabs(pv - cd.probe) <= qMax(1e-6, pv * 1e-4)) {
                matchIdx = i;
                break;
            }
        }
        if (matchIdx >= 0) {
            m_probeCombo->setCurrentIndex(matchIdx);
        } else {
            m_probeCombo->setCurrentIndex(-1);
            m_probeCombo->setEditText(QStringLiteral("%1×").arg(cd.probe, 0, 'g', 6));
        }
    }
    if (m_unitCombo && !m_unitCombo->hasFocus() &&
        (!m_unitCombo->lineEdit() || !m_unitCombo->lineEdit()->hasFocus())) {
        const QSignalBlocker ub(m_unitCombo);
        const int uIdx = m_unitCombo->findText(unit);
        if (uIdx >= 0) m_unitCombo->setCurrentIndex(uIdx);
        else {
            m_unitCombo->setCurrentIndex(-1);
            m_unitCombo->setEditText(unit);
        }
    }

    const QString vdivSuffix = QStringLiteral(" %1/div").arg(unit);
    const QString offSuffix = QStringLiteral(" %1").arg(unit);
    if (!m_voltDivSpin->hasFocus()) {
        if (m_voltDivSpin->suffix() != vdivSuffix)
            m_voltDivSpin->setSuffix(vdivSuffix);
        if (!qFuzzyCompare(1.0 + m_voltDivSpin->value(), 1.0 + cd.displayVoltPerDiv))
            m_voltDivSpin->setValue(cd.displayVoltPerDiv);
    }
    m_voltDivSpin->setEnabled(m_perChannelVertical);
    if (!m_offsetSpin->hasFocus()) {
        if (m_offsetSpin->suffix() != offSuffix)
            m_offsetSpin->setSuffix(offSuffix);
        if (!qFuzzyCompare(1.0 + m_offsetSpin->value(), 1.0 + cd.displayOffsetV))
            m_offsetSpin->setValue(cd.displayOffsetV);
    }
    m_offsetSpin->setEnabled(m_perChannelVertical);
    m_offsetZeroBtn->setEnabled(m_perChannelVertical);

    m_invertCheck->setChecked(cd.inverted);

    m_syncing = false;
}

void ChannelSidebarWidget::applyProbeFromUi()
{
    if (m_syncing || !m_model || m_selectedCh < 0 || m_selectedCh >= m_model->numChannels()) return;
    const auto &cd = m_model->channel(m_selectedCh);
    const double oldProbe = cd.probe > 0.0 ? cd.probe : 1.0;
    const QString oldUnit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;

    double parsed = oldProbe;
    if (m_probeCombo) {
        QString txt = m_probeCombo->currentText().trimmed();
        txt.remove(QChar(0x00D7));
        txt.remove(QLatin1Char('x'));
        txt.remove(QLatin1Char('X'));
        txt = txt.trimmed();
        bool ok = false;
        const double val = txt.toDouble(&ok);
        if (ok && std::isfinite(val) && val > 0.0)
            parsed = qBound(0.0001, val, 100000.0);
    }

    QString newUnit = oldUnit;
    if (m_unitCombo) {
        const QString u = m_unitCombo->currentText().trimmed().left(6);
        newUnit = u.isEmpty() ? QStringLiteral("V") : u;
    }

    const bool probeChanged = std::fabs(parsed - oldProbe) > qMax(1e-7, oldProbe * 1e-6);
    const bool unitChanged = (newUnit != oldUnit);
    if (!probeChanged && !unitChanged) {
        if (m_probeCombo) {
            const QSignalBlocker pb(m_probeCombo);
            const QString norm = QStringLiteral("%1×").arg(oldProbe, 0, 'g', 6);
            if (m_probeCombo->currentText() != norm) m_probeCombo->setEditText(norm);
        }
        return;
    }

    m_model->setChannelProbe(m_selectedCh, parsed, newUnit);
    if (probeChanged) {
        const double ratio = parsed / oldProbe;
        const double newVdiv = qBound(0.001, cd.displayVoltPerDiv * ratio, 1000000.0);
        const double newOff = qBound(-1e7, cd.displayOffsetV * ratio, 1e7);
        m_model->setChannelDisplayScale(m_selectedCh, newVdiv);
        m_model->setChannelDisplayOffset(m_selectedCh, newOff);
        emit channelDisplayVerticalChanged(m_selectedCh, newVdiv, newOff);
    }

    syncInspectorFromChannel();
    syncChannelRow(m_selectedCh);
    emit channelProbeChanged(m_selectedCh, oldProbe, parsed, newUnit);
}

void ChannelSidebarWidget::setSelectedChannel(int ch)
{
    if (!m_model || ch < 0 || ch >= m_model->numChannels()) return;
    if (m_selectedCh != ch) {
        m_selectedCh = ch;
        if (ch < m_tree->topLevelItemCount()) {
            const QSignalBlocker block(m_tree);
            m_tree->setCurrentItem(m_tree->topLevelItem(ch));
        }
        attachInspectorToCard(ch, m_inspectorExpanded);
        syncInspectorFromChannel();
    }
}

void ChannelSidebarWidget::setRunning(bool running)
{
    m_running = running;
    m_rangeCombo->setEnabled(!running);
    const bool is50 = m_model && m_supports50Ohm && m_model->isChannelImp50Ohm(m_selectedCh);
    m_rangeCombo->setToolTip(running
        ? QStringLiteral("运行中锁定输入量程，请先停止采集再修改")
        : (is50 ? QStringLiteral("50Ω 端接仅支持 DC/GND 耦合与 ±2.5V 及以下量程")
                : QStringLiteral("通道输入量程，单位 V")));
    if (m_impBtns[0]) m_impBtns[0]->setEnabled(!running);
    if (m_impBtns[1]) m_impBtns[1]->setEnabled(!running);
    m_clearAllBtn->setEnabled(!running);
    for (auto &sec : m_groups) {
        if (sec.allOnBtn) sec.allOnBtn->setEnabled(!running);
        if (sec.allOffBtn) sec.allOffBtn->setEnabled(!running);
    }
}

void ChannelSidebarWidget::setDeviceChannelCount(int count)
{
    const int maxCh = m_model ? m_model->numChannels() : int(WD6522_CHANNEL_COUNT);
    const int clamped = qBound(1, count, maxCh);
    m_deviceChannelCount = clamped;
    if (m_selectedCh >= m_deviceChannelCount)
        m_selectedCh = 0;
    rebuildTreeRows();
    rebuildCards();
    syncInspectorFromChannel();
}

void ChannelSidebarWidget::setDeviceRanges(uint8_t cardRange, uint16_t rangeMask)
{
    m_hasBoardCaps = false;
    m_supports50Ohm = false;
    m_cardRange = cardRange;
    m_rangeMask = rangeMask;
    updateImpedanceRowVisibility();
    populateRangeChoices(false);
    if (!m_model) return;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &cd = m_model->channelWritable(ch);
        if (m_rangeCombo->findData(cd.configuredRangeV) < 0) {
            int fallback = m_rangeCombo->findData(5.0);
            if (fallback < 0) fallback = 0;
            if (fallback >= 0) cd.configuredRangeV = m_rangeCombo->itemData(fallback).toDouble();
        }
    }
    syncFromModel();
}

void ChannelSidebarWidget::setDeviceBoardCaps(const board_caps_t &caps)
{
    m_boardCaps = caps;
    m_hasBoardCaps = true;
    m_cardRange = caps.card_range;
    m_supports50Ohm = (caps.cap_flags & FRAME_BOARD_CAP_IMP_50OHM) != 0;
    updateImpedanceRowVisibility();
    setDeviceChannelCount(int(caps.analog_channels));
    if (!m_model) return;
    const QVector<RangeChoice> allRanges = currentRangeChoices(false);
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &cd = m_model->channelWritable(ch);
        if (!m_supports50Ohm) {
            cd.imp50Ohm = false;
        }
        bool matched = false;
        for (const auto &rc : allRanges) {
            if (std::fabs(cd.configuredRangeV - rc.nominalV) < rc.nominalV * 0.01) {
                cd.configuredRangeV = rc.nominalV;
                matched = true;
                break;
            }
        }
        if (!matched && !allRanges.isEmpty()) {
            double fallback = allRanges.last().nominalV;
            for (const auto &rc : allRanges) {
                if (std::fabs(rc.nominalV - 5.0) < 0.05) {
                    fallback = rc.nominalV;
                    break;
                }
            }
            cd.configuredRangeV = fallback;
        }
        if (m_supports50Ohm && cd.imp50Ohm)
            enforce50OhmInterlock(ch, false);
    }
    syncFromModel();
}

void ChannelSidebarWidget::resetToLegacyDevice(uint8_t cardRange, uint16_t rangeMask, int analogChannels)
{
    m_boardCaps = {};
    m_hasBoardCaps = false;
    m_supports50Ohm = false;
    m_cardRange = cardRange;
    m_rangeMask = rangeMask;
    updateImpedanceRowVisibility();
    if (m_model) {
        for (int ch = 0; ch < m_model->numChannels(); ++ch)
            m_model->channelWritable(ch).imp50Ohm = false;
    }
    setDeviceChannelCount(analogChannels);
    setDeviceRanges(cardRange, rangeMask);
}

void ChannelSidebarWidget::setPerChannelVerticalEnabled(bool enabled)
{
    m_perChannelVertical = enabled;
    if (m_coaxBox) m_coaxBox->setVisible(!enabled);
    syncInspectorFromChannel();
}

void ChannelSidebarWidget::syncCoaxVertical(double vPerDiv, double offsetVal, const QString &unit)
{
    if (!m_coaxVoltDivSpin || !m_coaxOffsetSpin) return;
    const QString u = unit.isEmpty() ? QStringLiteral("V") : unit;
    const QString vSuf = QStringLiteral(" %1/div").arg(u);
    const QString oSuf = QStringLiteral(" %1").arg(u);
    const bool prev = m_syncing;
    m_syncing = true;
    if (!m_coaxVoltDivSpin->hasFocus()) {
        if (m_coaxVoltDivSpin->suffix() != vSuf) m_coaxVoltDivSpin->setSuffix(vSuf);
        if (!qFuzzyCompare(1.0 + m_coaxVoltDivSpin->value(), 1.0 + vPerDiv))
            m_coaxVoltDivSpin->setValue(vPerDiv);
    }
    if (!m_coaxOffsetSpin->hasFocus()) {
        if (m_coaxOffsetSpin->suffix() != oSuf) m_coaxOffsetSpin->setSuffix(oSuf);
        if (!qFuzzyCompare(1.0 + m_coaxOffsetSpin->value(), 1.0 + offsetVal))
            m_coaxOffsetSpin->setValue(offsetVal);
    }
    m_syncing = prev;
}

void ChannelSidebarWidget::syncFromModel()
{
    if (!m_model) return;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) syncChannelRow(ch);
    updateTreeFilter();
    syncInspectorFromChannel();
}

void ChannelSidebarWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
}
