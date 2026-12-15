#include "channel_quick_popup.h"

#include "si_unit_input.h"
#include "waveformmodel.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QColorDialog>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QScreen>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <cmath>

namespace {

QString segPillCss(int idx, int total)
{
    QString rad;
    if (total <= 1) rad = QStringLiteral("border-radius:4px;");
    else if (idx == 0) rad = QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px; border-right:none;");
    else if (idx == total - 1) rad = QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px;");
    else rad = QStringLiteral("border-radius:0px; border-right:none;");

    return QStringLiteral(
        "QPushButton { background:#0B121D; color:#94A3B8; border:1px solid #24354B;"
        " padding:3px 10px; font-size:11px; font-weight:600; %1 }"
        "QPushButton:hover:enabled { color:#F1F5F9; border-color:#38BDF8; }"
        "QPushButton:checked { background:#133852; color:#FFFFFF; border-color:#38BDF8; }"
        "QPushButton:disabled { color:#475569; background:#080D15; }").arg(rad);
}

void positionPopupAboveOrBelow(QWidget *popup, const QRect &anchorGlobal)
{
    popup->adjustSize();
    const QSize sz = popup->sizeHint().expandedTo(popup->size());
    QScreen *scr = QApplication::screenAt(anchorGlobal.center());
    if (!scr) scr = QApplication::primaryScreen();
    const QRect avail = scr ? scr->availableGeometry() : QRect(0, 0, 1920, 1080);

    int x = anchorGlobal.left();
    if (x + sz.width() > avail.right() - 8)
        x = avail.right() - sz.width() - 8;
    if (x < avail.left() + 8)
        x = avail.left() + 8;

    int y = anchorGlobal.top() - sz.height() - 6;
    if (y < avail.top() + 8)
        y = anchorGlobal.bottom() + 6;
    popup->move(x, y);
}

} // namespace

ChannelQuickPopup::ChannelQuickPopup(QWidget *parent)
    : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint)
{
    setObjectName(QStringLiteral("channelQuickPopup"));
    setAttribute(Qt::WA_TranslucentBackground, true);
    setFixedWidth(316);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(9);

    // Header: color dot + CH badge + alias input + close/disable
    auto *hdr = new QHBoxLayout;
    hdr->setSpacing(6);
    m_colorBtn = new QPushButton(this);
    m_colorBtn->setFixedSize(16, 16);
    m_colorBtn->setCursor(Qt::PointingHandCursor);
    m_colorBtn->setToolTip(QStringLiteral("更改波形颜色"));
    connect(m_colorBtn, &QPushButton::clicked, this, [this]() {
        if (!m_model) return;
        const QColor cur = m_model->channel(m_ch).color;
        const QColor picked = QColorDialog::getColor(cur, this, QStringLiteral("选择通道波形颜色"));
        if (picked.isValid()) {
            m_model->setChannelColor(m_ch, picked);
            syncFromModel();
            emit channelModified(m_ch);
        }
    });
    hdr->addWidget(m_colorBtn);

    m_titleLbl = new QLabel(QStringLiteral("CH0"), this);
    m_titleLbl->setStyleSheet(QStringLiteral(
        "color:#F8FAFC; font-family:\"Consolas\", monospace; font-size:13px; font-weight:800; background:transparent;"));
    hdr->addWidget(m_titleLbl);

    m_aliasEdit = new QLineEdit(this);
    m_aliasEdit->setPlaceholderText(QStringLiteral("信号备注名称（如 CAN_H / 电源纹波）"));
    m_aliasEdit->setFixedHeight(24);
    m_aliasEdit->setStyleSheet(QStringLiteral(
        "QLineEdit { background:#080E18; color:#E2E8F0; border:1px solid #223348; border-radius:4px; padding:0px 7px; font-size:11px; }"
        "QLineEdit:focus { border-color:#38BDF8; }"));
    connect(m_aliasEdit, &QLineEdit::editingFinished, this, [this]() {
        if (m_updating || !m_model) return;
        m_model->setChannelAlias(m_ch, m_aliasEdit->text().trimmed());
        emit channelModified(m_ch);
    });
    hdr->addWidget(m_aliasEdit, 1);
    root->addLayout(hdr);

    auto makeKeyLbl = [this](const QString &t) {
        auto *l = new QLabel(t, this);
        l->setStyleSheet(QStringLiteral("color:#8CA3BC; font-size:11px; background:transparent;"));
        l->setFixedWidth(56);
        return l;
    };

    // Vertical Scale row + quick preset pills
    {
        auto *row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeKeyLbl(QStringLiteral("垂直档位")));
        m_vdivSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QStringLiteral("/div"), true, this);
        m_vdivSpin->setRange(0.001, 10000.0);
        m_vdivSpin->setFixedHeight(26);
        m_vdivSpin->setToolTip(QStringLiteral("支持直接输入 20m、500mV、2V 等物理单位，滚轮按 1-2-5 步进"));
        connect(m_vdivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
            if (m_updating || !m_model) return;
            m_model->setChannelDisplayScale(m_ch, v);
            emit channelModified(m_ch);
        });
        row->addWidget(m_vdivSpin, 1);
        root->addLayout(row);

        auto *presetRow = new QHBoxLayout;
        presetRow->setContentsMargins(62, 0, 0, 0);
        presetRow->setSpacing(4);
        const struct { const char *txt; double val; } kPresets[] = {
            {"20mV", 0.02}, {"100mV", 0.1}, {"500mV", 0.5}, {"1V", 1.0}, {"2V", 2.0}, {"5V", 5.0}
        };
        for (const auto &pr : kPresets) {
            auto *b = new QPushButton(QString::fromLatin1(pr.txt), this);
            b->setFixedHeight(20);
            b->setCursor(Qt::PointingHandCursor);
            b->setStyleSheet(QStringLiteral(
                "QPushButton { background:#0D1623; color:#9FB4CA; border:1px solid #1E2E42; border-radius:3px;"
                " padding:0px 4px; font-family:\"Consolas\", monospace; font-size:10px; }"
                "QPushButton:hover { border-color:#38BDF8; color:#FFFFFF; background:#142538; }"));
            const double targetV = pr.val;
            connect(b, &QPushButton::clicked, this, [this, targetV]() {
                if (m_vdivSpin) m_vdivSpin->setValue(targetV);
            });
            presetRow->addWidget(b, 1);
        }
        root->addLayout(presetRow);
    }

    // Vertical Offset row
    {
        auto *row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeKeyLbl(QStringLiteral("基线偏置")));
        m_voffSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QString(), false, this);
        m_voffSpin->setRange(-10000.0, 10000.0);
        m_voffSpin->setSingleStep(0.2);
        m_voffSpin->setFixedHeight(26);
        m_voffSpin->setToolTip(QStringLiteral("支持直接输入 -1.5V、250m 等物理单位"));
        connect(m_voffSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
            if (m_updating || !m_model) return;
            m_model->setChannelDisplayOffset(m_ch, v);
            emit channelModified(m_ch);
        });
        row->addWidget(m_voffSpin, 1);

        auto *zeroBtn = new QPushButton(QStringLiteral("归零"), this);
        zeroBtn->setFixedHeight(26);
        zeroBtn->setFixedWidth(44);
        zeroBtn->setCursor(Qt::PointingHandCursor);
        zeroBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#111C2B; color:#CBD5E1; border:1px solid #263950; border-radius:4px; font-size:11px; }"
            "QPushButton:hover { border-color:#38BDF8; color:#FFFFFF; }"));
        connect(zeroBtn, &QPushButton::clicked, this, [this]() {
            if (m_voffSpin) m_voffSpin->setValue(0.0);
        });
        row->addWidget(zeroBtn);
        root->addLayout(row);
    }

    // Coupling segmented buttons
    {
        auto *row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeKeyLbl(QStringLiteral("输入耦合")));
        auto *seg = new QWidget(this);
        auto *segLay = new QHBoxLayout(seg);
        segLay->setContentsMargins(0, 0, 0, 0);
        segLay->setSpacing(0);
        m_cplGroup = new QButtonGroup(this);
        const char *labels[3] = {"DC 直流", "AC 交流", "GND 接地"};
        for (int i = 0; i < 3; ++i) {
            m_cplBtns[i] = new QPushButton(QString::fromUtf8(labels[i]), seg);
            m_cplBtns[i]->setCheckable(true);
            m_cplBtns[i]->setFixedHeight(24);
            m_cplBtns[i]->setCursor(Qt::PointingHandCursor);
            m_cplBtns[i]->setStyleSheet(segPillCss(i, 3));
            m_cplGroup->addButton(m_cplBtns[i], i);
            segLay->addWidget(m_cplBtns[i], 1);
        }
        connect(m_cplGroup, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int id) {
            if (m_updating || !m_model) return;
            m_model->setChannelCoupling(m_ch, static_cast<CouplingMode>(qBound(0, id, 2)));
            emit channelModified(m_ch);
        });
        row->addWidget(seg, 1);
        root->addLayout(row);
    }

    // Probe attenuation segmented buttons
    {
        auto *row = new QHBoxLayout;
        row->setSpacing(6);
        row->addWidget(makeKeyLbl(QStringLiteral("探头倍率")));
        auto *seg = new QWidget(this);
        auto *segLay = new QHBoxLayout(seg);
        segLay->setContentsMargins(0, 0, 0, 0);
        segLay->setSpacing(0);
        m_probeGroup = new QButtonGroup(this);
        const char *pLabels[3] = {"1×", "10×", "100×"};
        for (int i = 0; i < 3; ++i) {
            m_probeBtns[i] = new QPushButton(QString::fromUtf8(pLabels[i]), seg);
            m_probeBtns[i]->setCheckable(true);
            m_probeBtns[i]->setFixedHeight(24);
            m_probeBtns[i]->setCursor(Qt::PointingHandCursor);
            m_probeBtns[i]->setStyleSheet(segPillCss(i, 3));
            m_probeGroup->addButton(m_probeBtns[i], i);
            segLay->addWidget(m_probeBtns[i], 1);
        }
        connect(m_probeGroup, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int id) {
            if (m_updating || !m_model) return;
            const double mult = (id == 1) ? 10.0 : (id == 2 ? 100.0 : 1.0);
            m_model->setChannelProbe(m_ch, mult, m_model->channel(m_ch).unit);
            emit channelModified(m_ch);
        });
        row->addWidget(seg, 1);
        root->addLayout(row);
    }

    // Invert + 20MHz BW Limit + Footer buttons
    {
        auto *optRow = new QHBoxLayout;
        optRow->setContentsMargins(62, 0, 0, 0);
        optRow->setSpacing(14);
        m_invertCheck = new QCheckBox(QStringLiteral("波形反相"), this);
        m_bw20mCheck = new QCheckBox(QStringLiteral("20MHz 带宽限制"), this);
        connect(m_invertCheck, &QCheckBox::toggled, this, [this](bool on) {
            if (m_updating || !m_model) return;
            m_model->setChannelInverted(m_ch, on);
            emit channelModified(m_ch);
        });
        connect(m_bw20mCheck, &QCheckBox::toggled, this, [this](bool on) {
            if (m_updating || !m_model) return;
            m_model->setChannelBwLimitHz(m_ch, on ? 20000000 : 0);
            emit channelModified(m_ch);
        });
        optRow->addWidget(m_invertCheck);
        optRow->addWidget(m_bw20mCheck);
        optRow->addStretch(1);
        root->addLayout(optRow);
    }

    // Bottom action bar
    {
        auto *foot = new QHBoxLayout;
        foot->setSpacing(6);
        auto *moreBtn = new QPushButton(QStringLiteral("打开完整通道面板…"), this);
        moreBtn->setFixedHeight(25);
        moreBtn->setCursor(Qt::PointingHandCursor);
        moreBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#0F1826; color:#94A3B8; border:1px solid #223348; border-radius:4px; padding:0px 10px; font-size:11px; }"
            "QPushButton:hover { color:#F1F5F9; border-color:#38BDF8; }"));
        connect(moreBtn, &QPushButton::clicked, this, [this]() {
            const int c = m_ch;
            close();
            emit openFullSidebarRequested(c);
        });

        m_disableBtn = new QPushButton(QStringLiteral("关闭此通道"), this);
        m_disableBtn->setFixedHeight(25);
        m_disableBtn->setCursor(Qt::PointingHandCursor);
        m_disableBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#23131A; color:#FDA4AF; border:1px solid #582534; border-radius:4px; padding:0px 10px; font-size:11px; }"
            "QPushButton:hover:enabled { background:#3B1824; border-color:#F43F5E; color:#FFFFFF; }"
            "QPushButton:disabled { color:#4E5E72; background:#0B111A; border-color:#1B2636; }"));
        connect(m_disableBtn, &QPushButton::clicked, this, [this]() {
            const int c = m_ch;
            close();
            emit disableChannelRequested(c);
        });

        foot->addWidget(moreBtn, 1);
        foot->addWidget(m_disableBtn, 0);
        root->addLayout(foot);
    }
}

void ChannelQuickPopup::openForChannel(WaveformModel *model, int ch, bool canChangeHardware,
                                       const QRect &anchorGlobalRect)
{
    if (!model || ch < 0 || ch >= model->numChannels()) return;
    m_model = model;
    m_ch = ch;
    syncFromModel();
    if (m_disableBtn) m_disableBtn->setEnabled(canChangeHardware);
    for (auto *b : m_cplBtns) if (b) b->setEnabled(canChangeHardware);
    positionPopupAboveOrBelow(this, anchorGlobalRect);
    show();
    raise();
}

void ChannelQuickPopup::syncFromModel()
{
    if (!m_model || m_ch < 0 || m_ch >= m_model->numChannels()) return;
    m_updating = true;
    const auto &cd = m_model->channel(m_ch);
    m_accent = cd.color;

    m_colorBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:%1; border:1.5px solid #F8FAFC; border-radius:8px; }")
        .arg(cd.color.name()));
    m_titleLbl->setText(QStringLiteral("CH%1").arg(m_ch));
    m_aliasEdit->setText(cd.alias);

    const QString unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
    m_vdivSpin->setBaseUnitSymbol(unit);
    m_vdivSpin->setValue(cd.displayVoltPerDiv);
    m_voffSpin->setBaseUnitSymbol(unit);
    m_voffSpin->setSingleStep(qMax(0.001, cd.displayVoltPerDiv * 0.2));
    m_voffSpin->setValue(cd.displayOffsetV);

    const int cplIdx = qBound(0, static_cast<int>(cd.coupling), 2);
    if (m_cplBtns[cplIdx]) m_cplBtns[cplIdx]->setChecked(true);

    int prbIdx = 0;
    if (std::fabs(cd.probe - 10.0) < 0.5) prbIdx = 1;
    else if (std::fabs(cd.probe - 100.0) < 5.0) prbIdx = 2;
    if (m_probeBtns[prbIdx]) m_probeBtns[prbIdx]->setChecked(true);

    m_invertCheck->setChecked(cd.inverted);
    m_bw20mCheck->setChecked(cd.bwLimitHz > 0);
    m_updating = false;
    update();
}

void ChannelQuickPopup::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(QPen(QColor(m_accent.red(), m_accent.green(), m_accent.blue(), 140), 1.2));
    p.setBrush(QColor(0x0A, 0x11, 0x1C, 248));
    p.drawRoundedRect(r, 8.0, 8.0);

    // Top accent bar
    p.setPen(Qt::NoPen);
    p.setBrush(m_accent);
    p.drawRoundedRect(QRectF(r.left() + 10.0, r.top() + 1.0, r.width() - 20.0, 2.5), 1.2, 1.2);
}

// ============================================================================
// AddChannelQuickPopup ("+" pill on waveform bottom bar)
// ============================================================================

AddChannelQuickPopup::AddChannelQuickPopup(QWidget *parent)
    : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint)
{
    setObjectName(QStringLiteral("addChannelQuickPopup"));
    setAttribute(Qt::WA_TranslucentBackground, true);

    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(12, 10, 12, 10);
    lay->setSpacing(6);

    auto *title = new QLabel(QStringLiteral("快速显隐采集通道"), this);
    title->setStyleSheet(QStringLiteral("color:#E2E8F0; font-size:11px; font-weight:700; background:transparent;"));
    lay->addWidget(title);

    m_gridHost = new QWidget(this);
    m_gridHost->setStyleSheet(QStringLiteral("background:transparent;"));
    lay->addWidget(m_gridHost);
}

void AddChannelQuickPopup::openForModel(WaveformModel *model, int maxChannels,
                                        quint32 plotMask, bool canEnableNew,
                                        const QRect &anchorGlobalRect)
{
    if (!model || !m_gridHost) return;
    delete m_gridHost->layout();
    for (QObject *child : m_gridHost->children())
        delete child;

    const int n = qBound(1, maxChannels, qMin(32, model->numChannels()));
    const int cols = (n <= 4) ? 4 : 8;
    auto *grid = new QGridLayout(m_gridHost);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(4);

    for (int ch = 0; ch < n; ++ch) {
        const auto &cd = model->channel(ch);
        const bool active = cd.enabled && ((plotMask & (1u << ch)) != 0);
        const QString lbl = cd.alias.trimmed().isEmpty()
            ? QStringLiteral("CH%1").arg(ch)
            : QStringLiteral("CH%1·%2").arg(ch).arg(cd.alias.trimmed().left(5));
        auto *btn = new QPushButton(lbl, m_gridHost);
        btn->setCheckable(true);
        btn->setChecked(active);
        btn->setEnabled(active || canEnableNew);
        btn->setFixedHeight(24);
        btn->setMinimumWidth(52);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(cd.displayName(ch));
        const QString colHex = cd.color.name();
        btn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#0D1522; color:#8FA6BF; border:1px solid #223348; border-radius:4px;"
            " padding:0px 5px; font-family:\"Consolas\", monospace; font-size:10px; font-weight:600; }"
            "QPushButton:hover:enabled { border-color:%1; color:#FFFFFF; }"
            "QPushButton:checked { background:#13293D; color:#FFFFFF; border:1.5px solid %1; }")
            .arg(colHex));
        connect(btn, &QPushButton::toggled, this, [this, ch](bool on) {
            emit toggleChannelRequested(ch, on);
        });
        grid->addWidget(btn, ch / cols, ch % cols);
    }

    positionPopupAboveOrBelow(this, anchorGlobalRect);
    show();
    raise();
}

void AddChannelQuickPopup::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(QPen(QColor(0x38, 0xBD, 0xF8, 130), 1.0));
    p.setBrush(QColor(0x0A, 0x11, 0x1C, 248));
    p.drawRoundedRect(r, 8.0, 8.0);
}
