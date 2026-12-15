#include "scope_quick_bar.h"
#include "frame_def.h"
#include "scope_icons.h"
#include "si_unit_input.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QDesktopWidget>
#include <QFocusEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QLinearGradient>
#include <QMenu>
#include <QPainter>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <cmath>
#include <functional>
#include <utility>

namespace {

class QuickBarFlowLayout final : public QLayout
{
public:
    explicit QuickBarFlowLayout(QWidget *parent = nullptr, int margin = 4, int hSpacing = 4, int vSpacing = 4)
        : QLayout(parent), m_hSpace(hSpacing), m_vSpace(vSpacing)
    {
        setContentsMargins(margin, margin, margin, margin);
    }

    ~QuickBarFlowLayout() override
    {
        while (QLayoutItem *item = takeAt(0))
            delete item;
    }

    void addItem(QLayoutItem *item) override { m_items.append(item); }
    int horizontalSpacing() const { return m_hSpace; }
    int verticalSpacing() const { return m_vSpace; }
    Qt::Orientations expandingDirections() const override { return Qt::Orientations(); }
    bool hasHeightForWidth() const override { return true; }

    int heightForWidth(int width) const override
    {
        return doLayout(QRect(0, 0, width, 0), true);
    }

    int count() const override { return m_items.size(); }
    QLayoutItem *itemAt(int index) const override { return m_items.value(index); }
    QLayoutItem *takeAt(int index) override
    {
        return (index >= 0 && index < m_items.size()) ? m_items.takeAt(index) : nullptr;
    }

    void setOnLayoutHeightChanged(std::function<void(int)> cb) { m_onLayoutHeightChanged = std::move(cb); }

    void setGeometry(const QRect &rect) override
    {
        QLayout::setGeometry(rect);
        const int usedH = doLayout(rect, false);
        if (m_onLayoutHeightChanged && rect.width() > 0 && usedH > 0)
            m_onLayoutHeightChanged(usedH);
    }

    QSize sizeHint() const override { return minimumSize(); }

    QSize minimumSize() const override
    {
        QSize size;
        for (const QLayoutItem *item : m_items)
            size = size.expandedTo(item->minimumSize());
        const QMargins m = contentsMargins();
        size += QSize(m.left() + m.right(), m.top() + m.bottom());
        return size;
    }

private:
    int doLayout(const QRect &rect, bool testOnly) const
    {
        int left = 0, top = 0, right = 0, bottom = 0;
        getContentsMargins(&left, &top, &right, &bottom);
        const QRect eff = rect.adjusted(left, top, -right, -bottom);
        int x = eff.x();
        int y = eff.y();
        int lineHeight = 0;

        for (QLayoutItem *item : m_items) {
            QWidget *w = item->widget();
            if (w && w->isHidden()) continue;
            const QSize hint = item->sizeHint();
            int nextX = x + hint.width() + m_hSpace;
            if (nextX - m_hSpace > eff.right() && lineHeight > 0) {
                x = eff.x();
                y += lineHeight + m_vSpace;
                nextX = x + hint.width() + m_hSpace;
                lineHeight = 0;
            }
            if (!testOnly)
                item->setGeometry(QRect(QPoint(x, y), hint));
            x = nextX;
            lineHeight = qMax(lineHeight, hint.height());
        }
        return y + lineHeight - rect.y() + bottom;
    }

    QList<QLayoutItem *> m_items;
    int m_hSpace = 4;
    int m_vSpace = 4;
    std::function<void(int)> m_onLayoutHeightChanged;
};

QString quickSegStyle(size_t index, size_t count)
{
    QString radius;
    if (count > 1) {
        if (index == 0) {
            radius = QStringLiteral("border-top-left-radius:2px; border-bottom-left-radius:2px;"
                                    " border-top-right-radius:0; border-bottom-right-radius:0; border-right:none;");
        } else if (index == count - 1) {
            radius = QStringLiteral("border-top-right-radius:2px; border-bottom-right-radius:2px;"
                                    " border-top-left-radius:0; border-bottom-left-radius:0; border-left:none;");
        } else {
            radius = QStringLiteral("border-radius:0;");
        }
    } else {
        radius = QStringLiteral("border-radius:2px;");
    }
    return QStringLiteral(
        "QPushButton { background:#141C28; color:#9EB2C7; border:1px solid #35475E;"
        " padding:0px 7px; font-size:11px; %1 }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:checked { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }")
        .arg(radius);
}

QString flyoutSegStyle(size_t index, size_t count)
{
    return quickSegStyle(index, count);
}

// 工业级哑光金属/硅胶 LED 背光实体按键（参考 Tektronix MSO / Keysight HD3 / R&S MXO 前面板按键）
class HardwareKeyButton final : public QPushButton
{
public:
    enum class Tone { Emerald, Crimson, Amber, Cyan };

    HardwareKeyButton(const QString &text, Tone tone, QWidget *parent = nullptr)
        : QPushButton(text, parent), m_tone(tone)
    {
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover, true);
        setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    }

    void setTone(Tone tone)
    {
        if (m_tone == tone) return;
        m_tone = tone;
        update();
    }

    void setArmed(bool armed)
    {
        if (m_armed == armed) return;
        m_armed = armed;
        update();
    }

    QSize sizeHint() const override
    {
        QFont f(QStringLiteral("Microsoft YaHei UI"));
        f.setPixelSize(12);
        f.setBold(true);
        const int textW = QFontMetrics(f).horizontalAdvance(text());
        return QSize(qMax(minimumWidth(), textW + 26), 30);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);

        const bool enabled = isEnabled();
        const bool down = enabled && isDown();
        const bool hover = enabled && underMouse() && !down;

        QColor faceCol, borderCol, dotCol, textCol;
        if (!enabled) {
            faceCol   = QColor(0x0E, 0x15, 0x20);
            borderCol = QColor(0x1E, 0x2B, 0x3D);
            dotCol    = QColor(0x3E, 0x4E, 0x62);
            textCol   = QColor(0x52, 0x64, 0x78);
        } else {
            switch (m_tone) {
            case Tone::Emerald:
                faceCol   = hover ? QColor(0x19, 0x66, 0x39) : QColor(0x14, 0x53, 0x2D);
                borderCol = hover ? QColor(0x34, 0xD3, 0x99) : QColor(0x22, 0xA0, 0x55);
                dotCol    = QColor(0x4A, 0xDE, 0x80);
                textCol   = QColor(0xEC, 0xFD, 0xF5);
                break;
            case Tone::Crimson:
                faceCol   = hover ? QColor(0x7A, 0x23, 0x32) : QColor(0x5C, 0x1A, 0x26);
                borderCol = hover ? QColor(0xFB, 0x71, 0x85) : QColor(0xC8, 0x3E, 0x52);
                dotCol    = QColor(0xFB, 0x71, 0x85);
                textCol   = QColor(0xFF, 0xF1, 0xF2);
                break;
            case Tone::Amber:
                if (m_armed) {
                    faceCol   = hover ? QColor(0x5A, 0x40, 0x10) : QColor(0x4A, 0x34, 0x0D);
                    borderCol = QColor(0xF5, 0x9E, 0x0B);
                    dotCol    = QColor(0xFD, 0xE0, 0x47);
                    textCol   = QColor(0xFF, 0xFB, 0xEB);
                } else {
                    faceCol   = hover ? QColor(0x1B, 0x28, 0x38) : QColor(0x10, 0x19, 0x26);
                    borderCol = hover ? QColor(0xF5, 0x9E, 0x0B) : QColor(0x2C, 0x40, 0x58);
                    dotCol    = QColor(0xFB, 0xBF, 0x24);
                    textCol   = QColor(0xDC, 0xE7, 0xF3);
                }
                break;
            case Tone::Cyan:
                faceCol   = hover ? QColor(0x19, 0x31, 0x47) : QColor(0x10, 0x19, 0x26);
                borderCol = hover ? QColor(0x38, 0xBD, 0xF8) : QColor(0x2C, 0x40, 0x58);
                dotCol    = QColor(0x38, 0xBD, 0xF8);
                textCol   = QColor(0xDC, 0xE7, 0xF3);
                break;
            }
            if (down) faceCol = faceCol.darker(115);
        }

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(borderCol, 1.0));
        p.setBrush(faceCol);
        p.drawRoundedRect(r, 5.0, 5.0);

        // 左侧圆润状态指示点 / 图标
        p.setPen(Qt::NoPen);
        p.setBrush(dotCol);
        const qreal cy = r.center().y();
        if (m_tone == Tone::Crimson) {
            p.drawRoundedRect(QRectF(r.left() + 9.0, cy - 3.5, 7.0, 7.0), 1.5, 1.5);
        } else if (m_tone == Tone::Emerald) {
            QPolygonF tri;
            tri << QPointF(r.left() + 9.5, cy - 4.2)
                << QPointF(r.left() + 16.5, cy)
                << QPointF(r.left() + 9.5, cy + 4.2);
            p.drawPolygon(tri);
        } else {
            p.drawEllipse(QPointF(r.left() + 11.5, cy), 3.0, 3.0);
        }

        QFont f(QStringLiteral("Microsoft YaHei UI"));
        f.setPixelSize(12);
        f.setBold(m_tone == Tone::Emerald || m_tone == Tone::Crimson || m_armed);
        p.setFont(f);
        p.setPen(textCol);
        p.drawText(r.adjusted(20.0, 0.0, -6.0, 0.0), Qt::AlignCenter, text());
    }

private:
    Tone m_tone;
    bool m_armed = false;
};

QString knobSpinStyle(const QString &fgHex)
{
    return QStringLiteral(
        "QDoubleSpinBox {"
        "  color:%1; background:#0D131D; border:1px solid #35475E;"
        "  border-radius:2px; padding:0px 4px; font-family:\"Consolas\", monospace; font-size:11px;"
        "}"
        "QDoubleSpinBox::up-button, QDoubleSpinBox::down-button {"
        "  width:0px; height:0px; border:none; background:transparent;"
        "}"
        "QDoubleSpinBox::up-arrow, QDoubleSpinBox::down-arrow {"
        "  image:none; width:0px; height:0px;"
        "}"
        "QDoubleSpinBox:hover:enabled { border-color:#39A5C8; }"
        "QDoubleSpinBox:focus { border-color:#00D4EE; background:#101928; }"
        "QDoubleSpinBox:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }")
        .arg(fgHex);
}

} // namespace

// ============================================================================
// TriggerFlyoutPopup
// ============================================================================

TriggerFlyoutPopup::TriggerFlyoutPopup(QWidget *parent)
    : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint)
{
    setObjectName(QStringLiteral("triggerFlyoutPopup"));
    setFrameShape(QFrame::StyledPanel);
    setMinimumWidth(290);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(10, 8, 10, 10);
    root->setSpacing(6);

    auto *titleLbl = new QLabel(QStringLiteral("触发条件配置"), this);
    titleLbl->setStyleSheet(QStringLiteral("color:#00D4EE; font-weight:bold; font-size:12px;"));
    root->addWidget(titleLbl);

    auto *form = new QFormLayout();
    form->setContentsMargins(0, 0, 0, 0);
    form->setVerticalSpacing(5);
    form->setHorizontalSpacing(8);

    m_modeWrap = new QWidget(this);
    auto *tmLay = new QHBoxLayout(m_modeWrap);
    tmLay->setContentsMargins(0, 0, 0, 0);
    tmLay->setSpacing(0);
    auto *tmGrp = new QButtonGroup(m_modeWrap);
    static const char *kTmLabels[] = {"软件", "边沿", "脉宽"};
    for (int i = 0; i < 3; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kTmLabels[i]), m_modeWrap);
        btn->setObjectName(QStringLiteral("flyoutTrigModeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(flyoutSegStyle(size_t(i), 3));
        tmGrp->addButton(btn, i);
        tmLay->addWidget(btn, 1);
        m_modeBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_inputsWrap->setVisible(i > 0);
            m_pulseRow->setVisible(i == 2);
            if (m_pulseLabel) m_pulseLabel->setVisible(i == 2);
            updateEdgeLabels(i);
            if (!m_updating) emit requestTrigModeChanged(i);
            adjustSize();
        });
    }
    m_modeBtns[0]->setChecked(true);
    form->addRow(QStringLiteral("触发方式"), m_modeWrap);

    m_inputsWrap = new QWidget(this);
    auto *inForm = new QFormLayout(m_inputsWrap);
    inForm->setContentsMargins(0, 0, 0, 0);
    inForm->setVerticalSpacing(5);
    inForm->setHorizontalSpacing(8);

    auto *polWrap = new QWidget(m_inputsWrap);
    auto *polLay = new QHBoxLayout(polWrap);
    polLay->setContentsMargins(0, 0, 0, 0);
    polLay->setSpacing(0);
    auto *polGrp = new QButtonGroup(polWrap);
    static const char *kPolLabels[] = {"正常", "自动"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kPolLabels[i]), polWrap);
        btn->setObjectName(QStringLiteral("flyoutTrigPolicyBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(flyoutSegStyle(size_t(i), 2));
        polGrp->addButton(btn, i);
        polLay->addWidget(btn, 1);
        m_policyBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (!m_updating) emit requestTriggerPolicyChanged(i == 1);
        });
    }
    m_policyBtns[0]->setChecked(true);
    inForm->addRow(QStringLiteral("运行策略"), polWrap);

    m_srcCombo = new QComboBox(m_inputsWrap);
    m_srcCombo->setObjectName(QStringLiteral("flyoutTrigSourceCombo"));
    m_srcCombo->setMaxVisibleItems(16);
    for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch)
        m_srcCombo->addItem(QStringLiteral("CH%1").arg(ch));
    connect(m_srcCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int ch) {
        if (!m_updating) emit requestTrigSourceChanged(ch);
    });
    inForm->addRow(QStringLiteral("触发源"), m_srcCombo);

    auto *edgeWrap = new QWidget(m_inputsWrap);
    auto *edgeLay = new QHBoxLayout(edgeWrap);
    edgeLay->setContentsMargins(0, 0, 0, 0);
    edgeLay->setSpacing(0);
    auto *edgeGrp = new QButtonGroup(edgeWrap);
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(edgeWrap);
        btn->setObjectName(QStringLiteral("flyoutTrigEdgeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(flyoutSegStyle(size_t(i), 2));
        edgeGrp->addButton(btn, i);
        edgeLay->addWidget(btn, 1);
        m_edgeBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (!m_updating) emit requestTrigEdgeChanged(i);
        });
    }
    m_edgeBtns[0]->setChecked(true);
    updateEdgeLabels(0);
    inForm->addRow(QStringLiteral("极性条件"), edgeWrap);

    m_pulseRow = new QWidget(m_inputsWrap);
    auto *prLay = new QHBoxLayout(m_pulseRow);
    prLay->setContentsMargins(0, 0, 0, 0);
    prLay->setSpacing(4);
    m_pulseMinSpin = new QDoubleSpinBox(m_pulseRow);
    m_pulseMinSpin->setRange(0.1, 6553.5);
    m_pulseMinSpin->setDecimals(1);
    m_pulseMinSpin->setValue(1.0);
    m_pulseMinSpin->setSuffix(QStringLiteral(" µs"));
    m_pulseMinSpin->setKeyboardTracking(false);
    m_pulseMaxSpin = new QDoubleSpinBox(m_pulseRow);
    m_pulseMaxSpin->setRange(0.1, 6553.5);
    m_pulseMaxSpin->setDecimals(1);
    m_pulseMaxSpin->setValue(100.0);
    m_pulseMaxSpin->setSuffix(QStringLiteral(" µs"));
    m_pulseMaxSpin->setKeyboardTracking(false);
    prLay->addWidget(m_pulseMinSpin, 1);
    prLay->addWidget(new QLabel(QStringLiteral("~"), m_pulseRow));
    prLay->addWidget(m_pulseMaxSpin, 1);
    inForm->addRow(QStringLiteral("脉宽区间"), m_pulseRow);
    m_pulseLabel = inForm->labelForField(m_pulseRow);
    m_pulseRow->hide();
    if (m_pulseLabel) m_pulseLabel->hide();

    auto emitPulse = [this]() {
        if (m_updating) return;
        const double mn = m_pulseMinSpin->value();
        const double mx = qMax(mn, m_pulseMaxSpin->value());
        if (mx != m_pulseMaxSpin->value()) {
            const QSignalBlocker b(m_pulseMaxSpin);
            m_pulseMaxSpin->setValue(mx);
        }
        emit requestPulseWidthChanged(mn, mx);
    };
    connect(m_pulseMinSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, emitPulse);
    connect(m_pulseMaxSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, emitPulse);

    form->addRow(m_inputsWrap);
    m_inputsWrap->hide();

    m_stateLabel = new QLabel(QStringLiteral("● 空闲"), this);
    m_stateLabel->setAlignment(Qt::AlignCenter);
    m_stateLabel->setStyleSheet(QStringLiteral(
        "background:#0D131D; color:#B0C4DE; border:1px solid #2A3A4F; border-radius:2px; padding:3px;"));
    form->addRow(QStringLiteral("当前状态"), m_stateLabel);

    root->addLayout(form);

    m_forceBtn = new QPushButton(QStringLiteral("强制触发"), this);
    m_forceBtn->setObjectName(QStringLiteral("flyoutForceTrigger"));
    m_forceBtn->setMinimumHeight(24);
    m_forceBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#E8B66D; border:1px solid #594A33; border-radius:2px; font-weight:bold; }"
        "QPushButton:hover:enabled { border-color:#E8B66D; background:#232018; }"
        "QPushButton:disabled { background:#101620; color:#5E6D80; border-color:#232F3F; }"));
    connect(m_forceBtn, &QPushButton::clicked, this, [this]() {
        emit requestForceTrigger();
        hide();
    });
    m_forceBtn->hide();
    root->addWidget(m_forceBtn);

    m_hintLabel = new QLabel(this);
    m_hintLabel->setWordWrap(true);
    m_hintLabel->setStyleSheet(QStringLiteral("color:#8FA3B8; font-size:11px;"));
    m_hintLabel->hide();
    root->addWidget(m_hintLabel);
}

void TriggerFlyoutPopup::updateEdgeLabels(int trigMode)
{
    if (trigMode == 2) {
        m_edgeBtns[0]->setText(QStringLiteral("正脉冲"));
        m_edgeBtns[1]->setText(QStringLiteral("负脉冲"));
    } else {
        m_edgeBtns[0]->setText(QStringLiteral("↑ 上升沿"));
        m_edgeBtns[1]->setText(QStringLiteral("↓ 下降沿"));
    }
}

void TriggerFlyoutPopup::setTriggerChannelCount(int count)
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

void TriggerFlyoutPopup::syncTriggerUi(int mode, int source, int edge, double pulseMinUs, double pulseMaxUs)
{
    const bool prev = m_updating;
    m_updating = true;
    const int m = qBound(0, mode, 2);
    m_modeBtns[m]->setChecked(true);
    m_inputsWrap->setVisible(m > 0);
    m_pulseRow->setVisible(m == 2);
    if (m_pulseLabel) m_pulseLabel->setVisible(m == 2);
    updateEdgeLabels(m);
    if (source >= 0 && source < m_srcCombo->count())
        m_srcCombo->setCurrentIndex(source);
    m_edgeBtns[qBound(0, edge, 1)]->setChecked(true);
    if (!m_pulseMinSpin->hasFocus()) m_pulseMinSpin->setValue(pulseMinUs);
    if (!m_pulseMaxSpin->hasFocus()) m_pulseMaxSpin->setValue(pulseMaxUs);
    m_updating = prev;
    if (isVisible()) adjustSize();
}

void TriggerFlyoutPopup::setTriggerConfiguration(bool locked, const QString &hint)
{
    m_modeWrap->setEnabled(!locked);
    m_inputsWrap->setEnabled(!locked);
    m_hintLabel->setText(hint);
    m_hintLabel->setVisible(!hint.isEmpty());
    if (isVisible()) adjustSize();
}

void TriggerFlyoutPopup::setTriggerPolicy(bool automatic, bool available)
{
    const bool prev = m_updating;
    m_updating = true;
    m_policyBtns[(automatic && available) ? 1 : 0]->setChecked(true);
    for (int i = 0; i < 2; ++i) m_policyBtns[i]->setEnabled(available);
    m_updating = prev;
}

void TriggerFlyoutPopup::setForceTriggerAvailable(bool visible, bool enabled, const QString &hint)
{
    m_forceBtn->setVisible(visible);
    m_forceBtn->setEnabled(enabled);
    m_forceBtn->setToolTip(hint);
    if (isVisible()) adjustSize();
}

void TriggerFlyoutPopup::setTrigStateText(const QString &statusText, const QString &colorHex)
{
    const QString txt = QStringLiteral("● %1").arg(statusText);
    if (m_stateLabel->text() != txt)
        m_stateLabel->setText(txt);
    if (m_lastFlyoutStateColor != colorHex) {
        m_lastFlyoutStateColor = colorHex;
        m_stateLabel->setStyleSheet(QStringLiteral(
            "background:#0D131D; color:%1; border:1px solid #2A3A4F; border-radius:2px; padding:3px;")
            .arg(colorHex));
    }
}

// ============================================================================
// ScopeQuickBar
// ============================================================================

QFrame *ScopeQuickBar::makeSectionCard(const QString &title, QWidget *&bodyOut,
                                       const QString &accentHex,
                                       const QString &bgHex,
                                       const QString &borderHex,
                                       const QString &textHex)
{
    auto *card = new QFrame(this);
    card->setObjectName(QStringLiteral("quickSectionCard"));
    card->setStyleSheet(QStringLiteral(
        "QFrame#quickSectionCard {"
        "  background:#111926; border:1px solid #2A3C54; border-radius:2px;"
        "}"));
    auto *lay = new QHBoxLayout(card);
    lay->setContentsMargins(3, 2, 3, 2);
    lay->setSpacing(2);

    if (!title.isEmpty()) {
        const QString acc = accentHex.isEmpty() ? QStringLiteral("#38D6F5") : accentHex;
        const QString bg = bgHex.isEmpty() ? QStringLiteral("#122638") : bgHex;
        const QString bd = borderHex.isEmpty() ? QStringLiteral("#2D6080") : borderHex;
        const QString fg = textHex.isEmpty() ? QStringLiteral("#E6F8FF") : textHex;
        auto *tag = new QLabel(title, card);
        tag->setStyleSheet(QStringLiteral(
            "color:%1; font-size:11px; font-weight:bold; background:%2;"
            " border:1px solid %3; border-left:3px solid %4; border-radius:2px; padding:1px 5px 1px 4px;")
            .arg(fg, bg, bd, acc));
        lay->addWidget(tag);
    }

    bodyOut = new QWidget(card);
    bodyOut->setObjectName(QStringLiteral("quickSectionBody"));
    bodyOut->setStyleSheet(QStringLiteral("QWidget#quickSectionBody { background:transparent; border:none; }"));
    lay->addWidget(bodyOut);
    return card;
}

QPushButton *ScopeQuickBar::makeStepButton(const QString &text, const QString &objName, QWidget *parent)
{
    auto *btn = new QPushButton(text, parent);
    btn->setObjectName(objName);
    btn->setFixedSize(17, 24);
    btn->setAutoRepeat(true);
    btn->setAutoRepeatDelay(300);
    btn->setAutoRepeatInterval(60);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:0px; font-weight:bold; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; background:#203044; }"
        "QPushButton:pressed:enabled { background:#183E56; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }"));
    return btn;
}

double ScopeQuickBar::stepOneTwoFive(double current, int steps, double minVal, double maxVal)
{
    if (steps == 0) return qBound(minVal, current, maxVal);
    double val = qMax(minVal, current);
    const int n = std::abs(steps);
    const bool up = steps > 0;
    for (int i = 0; i < n; ++i) {
        const double decade = std::pow(10.0, std::floor(std::log10(val)));
        const double limit = val * (up ? (1.0 + 1e-9) : (1.0 - 1e-9));
        double next = up ? maxVal : minVal;
        for (double mult : {0.5, 1.0, 2.0, 5.0, 10.0, 20.0}) {
            const double cand = mult * decade;
            if (up && cand > limit) next = qMin(next, cand);
            if (!up && cand < limit) next = qMax(next, cand);
        }
        val = qBound(minVal, next, maxVal);
    }
    return val;
}

namespace {
void updateTimeBaseSpinDecimals(QDoubleSpinBox *spin, double val, bool editing)
{
    if (!spin || qobject_cast<SiDoubleSpinBox *>(spin)) return;
    int target = editing ? 5 : (val < 0.001 ? 5 : (val < 1.0 ? 3 : 2));
    if (!editing && target < 5) {
        const double scale = std::pow(10.0, target);
        if (std::fabs(val * scale - std::round(val * scale)) > 1e-6)
            target = 5;
    }
    if (spin->decimals() != target) {
        const QSignalBlocker blocker(spin);
        spin->setDecimals(target);
    }
}

void updateHPosSpinDecimals(QDoubleSpinBox *spin, double timeBaseMs, double val, bool editing)
{
    if (!spin || qobject_cast<SiDoubleSpinBox *>(spin)) return;
    int target = editing ? 6 : (timeBaseMs < 0.001 ? 6 : (timeBaseMs < 0.1 ? 4 : 3));
    if (!editing && target < 6) {
        const double scale = std::pow(10.0, target);
        if (std::fabs(val * scale - std::round(val * scale)) > 1e-6)
            target = 6;
    }
    if (spin->decimals() != target) {
        const QSignalBlocker blocker(spin);
        spin->setDecimals(target);
    }
}
} // namespace

ScopeQuickBar::ScopeQuickBar(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("scopeQuickBar"));
    setStyleSheet(QStringLiteral("ScopeQuickBar#scopeQuickBar { background:#0B1019; }"));

    auto *flow = new QuickBarFlowLayout(this, 2, 3, 2);
    flow->setOnLayoutHeightChanged([this](int h) { applyCompactHeight(h); });

    const QString compactBtnCss = QStringLiteral(
        "QPushButton, QToolButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:0px 6px; font-size:11px; }"
        "QPushButton:hover:enabled, QToolButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:checked { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }"
        "QPushButton:disabled, QToolButton:disabled { background:#101620; border-color:#232F3F; color:#5E6D80; }");

    // ------------------------------------------------------------------
    // 1. 采集主控区（放至顶部左上主栏，放大便于高频操控：运行/停止 · 单次 · 自动设置 · 导出）
    // ------------------------------------------------------------------
    QWidget *mainBody = nullptr;
    m_secMain = makeSectionCard(QString(), mainBody);
    m_secMain->setObjectName(QStringLiteral("mainControlPod"));
    m_secMain->setStyleSheet(QStringLiteral(
        "QFrame#mainControlPod { background: transparent; border: none; }"));
    if (auto *cardLay = qobject_cast<QHBoxLayout *>(m_secMain->layout())) {
        cardLay->setContentsMargins(0, 0, 0, 0);
        cardLay->setSpacing(0);
    }
    auto *mainLay = new QHBoxLayout(mainBody);
    mainLay->setContentsMargins(0, 0, 0, 0);
    mainLay->setSpacing(4);

    const QString mainToolBtnCss = QStringLiteral(
        "QPushButton { background:#101926; color:#DCE7F3; border:1px solid #2C4058;"
        " border-radius:5px; padding:0px 7px; font-size:12px; }"
        "QPushButton:hover:enabled { border-color:#38BDF8; color:#FFFFFF; background:#16222F; }"
        "QPushButton:disabled { background:#0B111A; border-color:#1B2736; color:#526478; }");

    m_acqBadgeLbl = new QLabel(QStringLiteral("STOP"), mainBody);
    m_acqBadgeLbl->setObjectName(QStringLiteral("quickAcqStatusBadge"));
    m_acqBadgeLbl->setAlignment(Qt::AlignCenter);
    m_acqBadgeLbl->setFixedHeight(28);
    m_acqBadgeLbl->hide();
    mainLay->addWidget(m_acqBadgeLbl);

    m_runBtn = new HardwareKeyButton(QStringLiteral("运行"), HardwareKeyButton::Tone::Emerald, mainBody);
    m_runBtn->setObjectName(QStringLiteral("quickRunButton"));
    m_runBtn->setFixedHeight(30);
    m_runBtn->setMinimumWidth(60);
    m_runBtn->setToolTip(QStringLiteral("连续运行 / 停止采集 (F5)"));
    connect(m_runBtn, &QPushButton::clicked, this, &ScopeQuickBar::requestRunStop);
    mainLay->addWidget(m_runBtn);

    m_singleBtn = new HardwareKeyButton(QStringLiteral("单次"), HardwareKeyButton::Tone::Amber, mainBody);
    m_singleBtn->setObjectName(QStringLiteral("quickSingleButton"));
    m_singleBtn->setFixedHeight(30);
    m_singleBtn->setMinimumWidth(56);
    m_singleBtn->setToolTip(QStringLiteral("单次捕获 (Single)：满足一次触发条件采满后自动停止并冻结波形"));
    connect(m_singleBtn, &QPushButton::clicked, this, &ScopeQuickBar::requestSingle);
    mainLay->addWidget(m_singleBtn);

    m_fitViewBtn = new QPushButton(QStringLiteral("适应全窗"), mainBody);
    m_fitViewBtn->setObjectName(QStringLiteral("quickFitViewBtn"));
    m_fitViewBtn->setFixedHeight(30);
    m_fitViewBtn->setMinimumWidth(68);
    m_fitViewBtn->setStyleSheet(mainToolBtnCss);
    m_fitViewBtn->setToolTip(QStringLiteral("调整时基使整段回放波形铺满视窗"));
    connect(m_fitViewBtn, &QPushButton::clicked, this, &ScopeQuickBar::requestFitView);
    m_fitViewBtn->hide();
    mainLay->addWidget(m_fitViewBtn);

    m_autoBtn = new HardwareKeyButton(QStringLiteral("自动设置"), HardwareKeyButton::Tone::Cyan, mainBody);
    m_autoBtn->setObjectName(QStringLiteral("quickAutoBtn"));
    m_autoBtn->setFixedHeight(30);
    m_autoBtn->setMinimumWidth(76);
    m_autoBtn->setToolTip(QStringLiteral("自动设置 (Autoset)：自动识别信号幅值与频率，匹配最佳 V/div、ms/div 与 50% 触发电平"));
    connect(m_autoBtn, &QPushButton::clicked, this, &ScopeQuickBar::requestAutoSet);
    mainLay->addWidget(m_autoBtn);

    m_quickShotBtn = new QPushButton(QStringLiteral("截图"), mainBody);
    m_quickShotBtn->setObjectName(QStringLiteral("quickShotBtn"));
    m_quickShotBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Camera, QColor(0x9B, 0xB2, 0xC8), 13));
    m_quickShotBtn->setIconSize(QSize(13, 13));
    m_quickShotBtn->setFixedHeight(30);
    m_quickShotBtn->setMinimumWidth(56);
    m_quickShotBtn->setStyleSheet(mainToolBtnCss);
    m_quickShotBtn->setToolTip(QStringLiteral("保存波形截图 (.png)"));
    connect(m_quickShotBtn, &QPushButton::clicked, this, &ScopeQuickBar::requestExportScreenshot);
    mainLay->addWidget(m_quickShotBtn);

    m_exportBtn = new QToolButton(mainBody);
    m_exportBtn->setObjectName(QStringLiteral("quickExportBtn"));
    m_exportBtn->setText(QStringLiteral("导出"));
    m_exportBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Export, QColor(0x9B, 0xB2, 0xC8), 13));
    m_exportBtn->setIconSize(QSize(13, 13));
    m_exportBtn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_exportBtn->setFixedHeight(30);
    m_exportBtn->setMinimumWidth(64);
    m_exportBtn->setPopupMode(QToolButton::InstantPopup);
    m_exportBtn->setCursor(Qt::PointingHandCursor);
    m_exportBtn->setStyleSheet(QStringLiteral(
        "QToolButton#quickExportBtn { background:#101926; color:#DCE7F3; border:1px solid #2C4058; border-radius:5px;"
        " padding:0px 14px 0px 7px; font-size:12px; }"
        "QToolButton#quickExportBtn:hover:enabled { border-color:#38BDF8; color:#FFFFFF; background:#16222F; }"));
    auto *expMenu = new QMenu(m_exportBtn);
    expMenu->addAction(QStringLiteral("导出波形 (NI TDMS .tdms)..."), this, &ScopeQuickBar::requestSave);
    expMenu->addAction(QStringLiteral("导出 CSV 表格 (.csv)..."), this, &ScopeQuickBar::requestExportCsv);
    expMenu->addAction(QStringLiteral("保存波形截图 (.png)..."), this, &ScopeQuickBar::requestExportScreenshot);
    expMenu->addAction(QStringLiteral("生成测试报告 (.html)..."), this, &ScopeQuickBar::requestExportTestReport);
    m_exportRecordSelAct = expMenu->addAction(
        QStringLiteral("导出活动屏区间 (.tdms)..."), this, &ScopeQuickBar::requestExportRecordSelection);
    m_exportRecordSelAct->setVisible(false);
    m_presetSepAct = expMenu->addSeparator();
    m_presetActions << expMenu->addAction(QStringLiteral("保存配置预设 (.json)..."), this, &ScopeQuickBar::requestSavePreset);
    m_presetActions << expMenu->addAction(QStringLiteral("载入配置预设 (.json)..."), this, &ScopeQuickBar::requestLoadPreset);
    m_presetActions << expMenu->addAction(QStringLiteral("恢复默认设置"), this, &ScopeQuickBar::requestResetDefaults);
    m_exportBtn->setMenu(expMenu);
    mainLay->addWidget(m_exportBtn);
    // m_secMain 由 MainWindow::setupToolbar() 嵌入顶部左上主栏，不再占用常规快捷条空间

    // ------------------------------------------------------------------
    // 2. 垂直区（精简：位移与归零已在左侧通道面板与画布基准箭头提供，此处保留焦点通道、V/div 与叠加/共轴切换）
    // ------------------------------------------------------------------
    QWidget *vertBody = nullptr;
    m_secVert = makeSectionCard(QStringLiteral("垂直"), vertBody,
                                QStringLiteral("#38D6F5"), QStringLiteral("#122638"),
                                QStringLiteral("#2D6080"), QStringLiteral("#E6F8FF"));
    auto *vertLay = new QHBoxLayout(vertBody);
    vertLay->setContentsMargins(0, 0, 0, 0);
    vertLay->setSpacing(2);

    m_focusChCombo = new QComboBox(vertBody);
    m_focusChCombo->setObjectName(QStringLiteral("quickFocusChannelCombo"));
    m_focusChCombo->setMinimumWidth(68);
    m_focusChCombo->setFixedHeight(24);
    m_focusChCombo->setStyleSheet(QStringLiteral(
        "QComboBox { background:#0D131D; border:1px solid #35475E; border-radius:2px;"
        " padding:0px 4px; font-size:11px; font-weight:bold; color:#EAF6FC; }"));
    m_focusChCombo->setToolTip(QStringLiteral("当前焦点通道（左键点画布底部通道标签也可直接切换）"));
    connect(m_focusChCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_updating || idx < 0) return;
        const int ch = m_focusChCombo->itemData(idx).toInt();
        emit focusChannelSelected(ch);
    });
    vertLay->addWidget(m_focusChCombo);

    auto *vDown = makeStepButton(QStringLiteral("−"), QStringLiteral("quickVoltDownBtn"), vertBody);
    m_voltSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QStringLiteral("/div"), true, vertBody);
    m_voltSpin->setObjectName(QStringLiteral("quickVoltSpin"));
    m_voltSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_voltSpin->setRange(0.001, 1000000.0);
    m_voltSpin->setValue(1.0);
    m_voltSpin->setAlignment(Qt::AlignRight);
    m_voltSpin->setKeyboardTracking(false);
    m_voltSpin->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    m_voltSpin->setFixedSize(98, 24);
    m_voltSpin->setStyleSheet(knobSpinStyle(QStringLiteral("#7FE0FF")));
    m_voltSpin->setToolTip(QStringLiteral("垂直档位（支持直输 20m / 500mV / 1.5V 按回车生效；悬停滚轮按 1-2-5 调节；Shift 粗调 / Ctrl 微调）"));
    installSpinEditBehavior(m_voltSpin);
    auto *vUp = makeStepButton(QStringLiteral("+"), QStringLiteral("quickVoltUpBtn"), vertBody);
    connect(vDown, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobVoltScale, -1, QApplication::keyboardModifiers()); });
    connect(vUp, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobVoltScale, +1, QApplication::keyboardModifiers()); });
    connect(m_voltSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (m_updating) return;
        if (m_perChannel) emit focusVerticalChanged(v, m_vOffSpin->value());
        else emit unifiedVerticalScaleChanged(v);
    });
    vertLay->addWidget(vDown);
    vertLay->addWidget(m_voltSpin);
    vertLay->addWidget(vUp);

    // 保留隐藏的垂直位移状态模型（在通道设置面板或画布基准箭头调节，修改 V/div 时保持当前通道位移不变）
    m_vOffSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QString(), false, this);
    m_vOffSpin->setObjectName(QStringLiteral("quickVOffSpin"));
    m_vOffSpin->setRange(-1e7, 1e7);
    m_vOffSpin->setSingleStep(0.1);
    m_vOffSpin->hide();
    connect(m_vOffSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double off) {
        if (m_updating) return;
        if (m_perChannel) emit focusVerticalChanged(m_voltSpin->value(), off);
        else emit unifiedVerticalOffsetChanged(off);
    });
    m_vOffZeroBtn = makeStepButton(QStringLiteral("0"), QStringLiteral("quickVOffZeroBtn"), this);
    m_vOffZeroBtn->setAutoRepeat(false);
    m_vOffZeroBtn->hide();
    connect(m_vOffZeroBtn, &QPushButton::clicked, this, [this]() { m_vOffSpin->setValue(0.0); });

    m_vertModeBtn = new QPushButton(QStringLiteral("叠加"), vertBody);
    m_vertModeBtn->setObjectName(QStringLiteral("quickVertModeBtn"));
    m_vertModeBtn->setCheckable(true);
    m_vertModeBtn->setChecked(true);
    m_vertModeBtn->setMinimumWidth(38);
    m_vertModeBtn->setFixedHeight(24);
    m_vertModeBtn->setStyleSheet(compactBtnCss);
    m_vertModeBtn->setToolTip(QStringLiteral("叠加：各路使用自己的档位和零位；共轴：全屏使用同一垂直刻度和零位"));
    connect(m_vertModeBtn, &QPushButton::toggled, this, [this](bool checked) {
        m_perChannel = checked;
        m_vertModeBtn->setText(checked ? QStringLiteral("叠加") : QStringLiteral("共轴"));
        if (!m_updating) emit perChannelVerticalToggled(checked);
    });
    vertLay->addWidget(m_vertModeBtn);

    flow->addWidget(m_secVert);

    // ------------------------------------------------------------------
    // 3. 水平区
    // ------------------------------------------------------------------
    QWidget *horizBody = nullptr;
    m_secHoriz = makeSectionCard(QStringLiteral("水平"), horizBody,
                                 QStringLiteral("#3CD6A8"), QStringLiteral("#102826"),
                                 QStringLiteral("#286B5B"), QStringLiteral("#E0FDF3"));
    auto *horizLay = new QHBoxLayout(horizBody);
    horizLay->setContentsMargins(0, 0, 0, 0);
    horizLay->setSpacing(2);

    auto *tDown = makeStepButton(QStringLiteral("−"), QStringLiteral("quickTimeBaseDownBtn"), horizBody);
    m_timeBaseSpin = new SiDoubleSpinBox(1e-3, QStringLiteral("s"), QStringLiteral("/div"), true, horizBody);
    m_timeBaseSpin->setObjectName(QStringLiteral("quickTimeBaseSpin"));
    m_timeBaseSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_timeBaseSpin->setRange(0.00001, 1000000.0);
    m_timeBaseSpin->setValue(0.05);
    m_timeBaseSpin->setAlignment(Qt::AlignRight);
    m_timeBaseSpin->setKeyboardTracking(false);
    m_timeBaseSpin->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    m_timeBaseSpin->setFixedSize(106, 24);
    m_timeBaseSpin->setStyleSheet(knobSpinStyle(QStringLiteral("#7AF0CA")));
    m_timeBaseSpin->setToolTip(QStringLiteral("水平时基（支持直输 500n / 25u / 10ms 按回车生效，最低 10 ns/div；悬停滚轮按 1-2-5 调节；Shift 粗调 / Ctrl 微调）"));
    installSpinEditBehavior(m_timeBaseSpin);
    auto *tUp = makeStepButton(QStringLiteral("+"), QStringLiteral("quickTimeBaseUpBtn"), horizBody);
    connect(tDown, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobTimeScale, -1, QApplication::keyboardModifiers()); });
    connect(tUp, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobTimeScale, +1, QApplication::keyboardModifiers()); });
    connect(m_timeBaseSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double ms) {
        if (!isSpinEditing(m_timeBaseSpin))
            updateTimeBaseSpinDecimals(m_timeBaseSpin, ms, false);
        if (!m_updating) emit timeBaseChanged(ms);
    });
    horizLay->addWidget(tDown);
    horizLay->addWidget(m_timeBaseSpin);
    horizLay->addWidget(tUp);

    auto *hpLbl = new QLabel(QStringLiteral("位置"), horizBody);
    hpLbl->setStyleSheet(QStringLiteral("color:#D2FAEC; font-size:11px; font-weight:bold; padding-left:2px;"));
    horizLay->addWidget(hpLbl);

    auto *hLeft = makeStepButton(QStringLiteral("◀"), QStringLiteral("quickHPosLeftBtn"), horizBody);
    m_hPosSpin = new SiDoubleSpinBox(1e-3, QStringLiteral("s"), QString(), false, horizBody);
    m_hPosSpin->setObjectName(QStringLiteral("quickHPosSpin"));
    m_hPosSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_hPosSpin->setRange(-1e7, 1e7);
    m_hPosSpin->setSingleStep(0.01);
    m_hPosSpin->setAlignment(Qt::AlignRight);
    m_hPosSpin->setKeyboardTracking(false);
    m_hPosSpin->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    m_hPosSpin->setFixedSize(98, 24);
    m_hPosSpin->setStyleSheet(knobSpinStyle(QStringLiteral("#8CF5D5")));
    m_hPosSpin->setToolTip(QStringLiteral("水平位置 / 视窗中心时间（支持直输 -50u / 2.5ms 按回车生效；相对 T0 居中为 0）"));
    installSpinEditBehavior(m_hPosSpin);
    auto *hRight = makeStepButton(QStringLiteral("▶"), QStringLiteral("quickHPosRightBtn"), horizBody);
    m_resetT0Btn = new QPushButton(QStringLiteral("▼T0"), horizBody);
    m_resetT0Btn->setObjectName(QStringLiteral("quickResetT0Btn"));
    m_resetT0Btn->setMinimumWidth(42);
    m_resetT0Btn->setFixedHeight(24);
    m_resetT0Btn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#1C2230; color:#F7C970; border:1px solid #594A33;"
        " border-radius:2px; padding:0px 6px; font-weight:bold; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:#F7C970; background:#29241A; color:#FFE6AC; }"
        "QPushButton:pressed:enabled { background:#382E1B; }"));
    m_resetT0Btn->setToolTip(QStringLiteral("对齐到当前触发参考位置（默认 50% 居中）"));
    connect(hLeft, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobHorizOffset, -1, QApplication::keyboardModifiers()); });
    connect(hRight, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobHorizOffset, +1, QApplication::keyboardModifiers()); });
    connect(m_resetT0Btn, &QPushButton::clicked, this, &ScopeQuickBar::resetT0Requested);
    connect(m_hPosSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double offsetMs) {
        if (!m_updating) emit horizontalOffsetChanged(offsetMs);
    });
    horizLay->addWidget(hLeft);
    horizLay->addWidget(m_hPosSpin);
    horizLay->addWidget(hRight);
    horizLay->addWidget(m_resetT0Btn);

    m_zoomBtn = new QPushButton(QStringLiteral("Zoom"), horizBody);
    m_zoomBtn->setObjectName(QStringLiteral("quickZoomBtn"));
    m_zoomBtn->setCheckable(true);
    m_zoomBtn->setMinimumWidth(48);
    m_zoomBtn->setFixedHeight(24);
    m_zoomBtn->setStyleSheet(compactBtnCss);
    m_zoomBtn->setToolTip(QStringLiteral("开启/关闭双视窗局部放大"));
    connect(m_zoomBtn, &QPushButton::toggled, this, [this](bool on) {
        if (!m_updating) emit zoomToggled(on);
    });
    horizLay->addWidget(m_zoomBtn);

    flow->addWidget(m_secHoriz);

    // ------------------------------------------------------------------
    // 4. 触发区 + 轻量浮层弹窗
    // ------------------------------------------------------------------
    QWidget *trigBody = nullptr;
    m_secTrig = makeSectionCard(QStringLiteral("触发"), trigBody,
                                QStringLiteral("#F0B44C"), QStringLiteral("#2B2111"),
                                QStringLiteral("#7B5C28"), QStringLiteral("#FFF3D6"));
    auto *trigLay = new QHBoxLayout(trigBody);
    trigLay->setContentsMargins(0, 0, 0, 0);
    trigLay->setSpacing(2);

    m_trigCapsuleBtn = new QPushButton(QStringLiteral("● 软件 ▾"), trigBody);
    m_trigCapsuleBtn->setObjectName(QStringLiteral("quickTrigCapsuleBtn"));
    m_trigCapsuleBtn->setMinimumWidth(68);
    m_trigCapsuleBtn->setFixedHeight(24);
    m_trigCapsuleBtn->setStyleSheet(compactBtnCss);
    m_trigCapsuleBtn->setToolTip(QStringLiteral("点击弹出触发方式 / 触发源 / 边沿或脉宽配置浮层"));
    connect(m_trigCapsuleBtn, &QPushButton::clicked, this, &ScopeQuickBar::showTriggerFlyout);
    trigLay->addWidget(m_trigCapsuleBtn);

    auto *lDown = makeStepButton(QStringLiteral("−"), QStringLiteral("quickTrigLevelDownBtn"), trigBody);
    m_trigLevelSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QString(), false, trigBody);
    m_trigLevelSpin->setObjectName(QStringLiteral("quickTrigLevelSpin"));
    m_trigLevelSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_trigLevelSpin->setRange(-1000000.0, 1000000.0);
    m_trigLevelSpin->setSingleStep(0.05);
    m_trigLevelSpin->setAlignment(Qt::AlignRight);
    m_trigLevelSpin->setKeyboardTracking(false);
    m_trigLevelSpin->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
    m_trigLevelSpin->setFixedSize(82, 24);
    m_trigLevelSpin->setStyleSheet(knobSpinStyle(QStringLiteral("#E8B66D")));
    m_trigLevelSpin->setToolTip(QStringLiteral("触发电平（支持直输 1.65V / 250m 按回车生效；悬停滚轮直接调节；Shift 粗调 / Ctrl 微调）"));
    installSpinEditBehavior(m_trigLevelSpin);
    auto *lUp = makeStepButton(QStringLiteral("+"), QStringLiteral("quickTrigLevelUpBtn"), trigBody);
    m_halfLevelBtn = new QPushButton(QStringLiteral("50%"), trigBody);
    m_halfLevelBtn->setObjectName(QStringLiteral("quickHalfLevelBtn"));
    m_halfLevelBtn->setMinimumWidth(38);
    m_halfLevelBtn->setFixedHeight(24);
    m_halfLevelBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#E8B66D; border:1px solid #35475E;"
        " border-radius:2px; padding:0px 6px; font-weight:bold; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:#E8B66D; background:#232018; }"));
    m_halfLevelBtn->setToolTip(QStringLiteral("设为触发通道峰谷中点 50% 电平"));
    connect(lDown, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobTrigLevel, -1, QApplication::keyboardModifiers()); });
    connect(lUp, &QPushButton::clicked, this, [this]() { applyWheelKnobStep(KnobTrigLevel, +1, QApplication::keyboardModifiers()); });
    connect(m_halfLevelBtn, &QPushButton::clicked, this, &ScopeQuickBar::requestHalfTriggerLevel);
    connect(m_trigLevelSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_updating) emit requestTrigLevelChanged(v);
    });
    trigLay->addWidget(lDown);
    trigLay->addWidget(m_trigLevelSpin);
    trigLay->addWidget(lUp);
    trigLay->addWidget(m_halfLevelBtn);
    lDown->hide();
    m_trigLevelSpin->hide();
    lUp->hide();
    m_halfLevelBtn->hide();

    m_trigFlyout = new TriggerFlyoutPopup(this);
    connect(m_trigFlyout, &TriggerFlyoutPopup::requestTrigModeChanged, this, &ScopeQuickBar::requestTrigModeChanged);
    connect(m_trigFlyout, &TriggerFlyoutPopup::requestTriggerPolicyChanged, this, &ScopeQuickBar::requestTriggerPolicyChanged);
    connect(m_trigFlyout, &TriggerFlyoutPopup::requestTrigSourceChanged, this, &ScopeQuickBar::requestTrigSourceChanged);
    connect(m_trigFlyout, &TriggerFlyoutPopup::requestTrigEdgeChanged, this, &ScopeQuickBar::requestTrigEdgeChanged);
    connect(m_trigFlyout, &TriggerFlyoutPopup::requestPulseWidthChanged, this, &ScopeQuickBar::requestPulseWidthChanged);
    connect(m_trigFlyout, &TriggerFlyoutPopup::requestForceTrigger, this, &ScopeQuickBar::requestForceTrigger);

    // 触发完整配置保留在「采集·显示」面板中，常规快捷条不再重复展示
    m_secTrig->hide();

    // ------------------------------------------------------------------
    // 5. 光标快速区
    // ------------------------------------------------------------------
    QWidget *curBody = nullptr;
    m_secCursor = makeSectionCard(QStringLiteral("光标"), curBody,
                                  QStringLiteral("#9E8CFF"), QStringLiteral("#1C1933"),
                                  QStringLiteral("#4F4588"), QStringLiteral("#EFEBFF"));
    auto *curLay = new QHBoxLayout(curBody);
    curLay->setContentsMargins(0, 0, 0, 0);
    curLay->setSpacing(2);

    auto *segWrap = new QWidget(curBody);
    auto *segLay = new QHBoxLayout(segWrap);
    segLay->setContentsMargins(0, 0, 0, 0);
    segLay->setSpacing(0);
    auto *curGrp = new QButtonGroup(segWrap);
    const QStringList curLabels = {QStringLiteral("关"), QStringLiteral("X"),
                                   QStringLiteral("Y"), QStringLiteral("XY"), QStringLiteral("跟踪")};
    for (int i = 0; i < curLabels.size(); ++i) {
        auto *btn = new QPushButton(curLabels.at(i), segWrap);
        btn->setObjectName(QStringLiteral("quickCursorMode%1").arg(i));
        btn->setCheckable(true);
        btn->setFixedHeight(24);
        btn->setStyleSheet(quickSegStyle(size_t(i), size_t(curLabels.size())));
        curGrp->addButton(btn, i);
        m_cursorBtns[i] = btn;
        segLay->addWidget(btn);
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (!m_updating) emit requestCursorMode(i);
        });
    }
    m_cursorBtns[0]->setChecked(true);
    curLay->addWidget(segWrap);

    m_cursorPullBtn = new QPushButton(QStringLiteral("拉回"), curBody);
    m_cursorPullBtn->setObjectName(QStringLiteral("quickCursorPullBtn"));
    m_cursorPullBtn->setFixedHeight(24);
    m_cursorPullBtn->setMinimumWidth(38);
    m_cursorPullBtn->setStyleSheet(compactBtnCss);
    m_cursorPullBtn->setToolTip(QStringLiteral("将当前光标拉回可见视窗范围"));
    connect(m_cursorPullBtn, &QPushButton::clicked, this, &ScopeQuickBar::cursorPullToViewRequested);
    curLay->addWidget(m_cursorPullBtn);

    m_cursorSnapBtn = new QToolButton(curBody);
    m_cursorSnapBtn->setObjectName(QStringLiteral("quickCursorSnapBtn"));
    m_cursorSnapBtn->setText(QStringLiteral("吸附"));
    m_cursorSnapBtn->setFixedHeight(24);
    m_cursorSnapBtn->setMinimumWidth(44);
    m_cursorSnapBtn->setPopupMode(QToolButton::InstantPopup);
    m_cursorSnapBtn->setStyleSheet(QStringLiteral(
        "QToolButton { background:#182230; color:#C4D3E3; border:1px solid #35475E; border-radius:2px;"
        " padding:0px 14px 0px 6px; font-size:11px; }"
        "QToolButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QToolButton:disabled { background:#101620; border-color:#232F3F; color:#5E6D80; }"));
    auto *snapMenu = new QMenu(m_cursorSnapBtn);
    snapMenu->addAction(QStringLiteral("吸附峰/谷"), this, [this]() { emit cursorSnapRequested(CursorSnapTarget::PeakValley); });
    snapMenu->addAction(QStringLiteral("吸附上升沿 (10-90%)"), this, [this]() { emit cursorSnapRequested(CursorSnapTarget::Rising10_90); });
    snapMenu->addAction(QStringLiteral("吸附下降沿 (90-10%)"), this, [this]() { emit cursorSnapRequested(CursorSnapTarget::Falling90_10); });
    snapMenu->addSeparator();
    snapMenu->addAction(QStringLiteral("打开光标面板..."), this, &ScopeQuickBar::openFullCursorPanelRequested);
    m_cursorSnapBtn->setMenu(snapMenu);
    curLay->addWidget(m_cursorSnapBtn);

    // 光标完整配置已在顶部「功能 -> 光标」与独立「光标」面板提供，常规条不再重复展示
    m_secCursor->hide();
    updateAcqBadgeVisual();

    // Reserve space for every status using the styled label, including its padding.
    const QString initialBadge = m_acqBadgeLbl->text();
    int badgeWidth = 0;
    for (const auto &badge : {QStringLiteral("STOP"), QStringLiteral("REPLAY"),
                              QStringLiteral("SINGLE"), QStringLiteral("WAIT"),
                              QStringLiteral("AUTO"), QStringLiteral("TRIG'D"),
                              QStringLiteral("REC"), QStringLiteral("RUN")}) {
        m_acqBadgeLbl->setText(badge);
        badgeWidth = qMax(badgeWidth, m_acqBadgeLbl->sizeHint().width());
    }
    m_acqBadgeLbl->setText(initialBadge);
    m_acqBadgeLbl->setFixedWidth(badgeWidth);
}

void ScopeQuickBar::installSpinEditBehavior(QDoubleSpinBox *spin)
{
    if (!spin) return;
    spin->installEventFilter(this);
    if (QLineEdit *le = spin->findChild<QLineEdit *>())
        le->installEventFilter(this);
}

bool ScopeQuickBar::isSpinEditing(const QDoubleSpinBox *spin) const
{
    if (!spin) return false;
    if (spin->hasFocus()) return true;
    const QLineEdit *le = spin->findChild<QLineEdit *>();
    return le && le->hasFocus();
}

void ScopeQuickBar::syncSpinValueSafely(QDoubleSpinBox *spin, double value, const QString &suffix)
{
    if (!spin) return;
    const double clamped = qBound(spin->minimum(), value, spin->maximum());
    m_lastSyncedSpinVal.insert(spin, clamped);
    if (isSpinEditing(spin)) return;
    if (auto *si = qobject_cast<SiDoubleSpinBox *>(spin)) {
        if (!suffix.isEmpty())
            si->setBaseUnitSymbol(suffix);
    } else if (!suffix.isEmpty() && spin->suffix() != suffix) {
        spin->setSuffix(suffix);
    }
    if (std::fabs(spin->value() - clamped) > 1e-9)
        spin->setValue(clamped);
}

bool ScopeQuickBar::eventFilter(QObject *watched, QEvent *event)
{
    auto ownerSpinFor = [this](QObject *obj) -> QDoubleSpinBox * {
        for (QDoubleSpinBox *s : {m_voltSpin, m_vOffSpin, m_timeBaseSpin, m_hPosSpin, m_trigLevelSpin}) {
            if (!s) continue;
            if (obj == s || obj == s->findChild<QLineEdit *>())
                return s;
        }
        return nullptr;
    };

    if (event->type() == QEvent::FocusIn) {
        auto *fe = static_cast<QFocusEvent *>(event);
        if (QDoubleSpinBox *spin = ownerSpinFor(watched)) {
            if (spin == m_timeBaseSpin)
                updateTimeBaseSpinDecimals(m_timeBaseSpin, m_timeBaseSpin->value(), true);
            else if (spin == m_hPosSpin && m_timeBaseSpin)
                updateHPosSpinDecimals(m_hPosSpin, m_timeBaseSpin->value(), m_hPosSpin->value(), true);
            if (fe->reason() == Qt::MouseFocusReason) {
                m_selectAllOnRelease = spin->findChild<QLineEdit *>();
            }
        }
    } else if (event->type() == QEvent::FocusOut) {
        if (QDoubleSpinBox *spin = ownerSpinFor(watched)) {
            if (spin == m_timeBaseSpin)
                updateTimeBaseSpinDecimals(m_timeBaseSpin, m_timeBaseSpin->value(), false);
            else if (spin == m_hPosSpin && m_timeBaseSpin)
                updateHPosSpinDecimals(m_hPosSpin, m_timeBaseSpin->value(), m_hPosSpin->value(), false);
        }
    } else if (event->type() == QEvent::MouseButtonRelease) {
        if (m_selectAllOnRelease && watched == m_selectAllOnRelease) {
            QLineEdit *le = m_selectAllOnRelease;
            m_selectAllOnRelease = nullptr;
            if (!le->hasSelectedText()) {
                if (QDoubleSpinBox *spin = ownerSpinFor(le))
                    spin->selectAll();
            }
        }
    } else if (event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (QDoubleSpinBox *spin = ownerSpinFor(watched)) {
            if (ke->key() == Qt::Key_Escape) {
                const bool prev = m_updating;
                m_updating = true;
                if (m_lastSyncedSpinVal.contains(spin))
                    spin->setValue(m_lastSyncedSpinVal.value(spin));
                else
                    spin->setValue(spin->value());
                m_updating = prev;
                spin->clearFocus();
                return true;
            }
            if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
                spin->interpretText();
                QTimer::singleShot(0, spin, [spin]() {
                    if (spin) spin->clearFocus();
                });
                return true;
            }
        }
    } else if (event->type() == QEvent::Wheel) {
        auto *we = static_cast<QWheelEvent *>(event);
        const int dy = we->angleDelta().y();
        if (dy == 0) return true;
        const int dir = (dy > 0) ? 1 : -1;
        QDoubleSpinBox *spin = ownerSpinFor(watched);
        if (spin == m_voltSpin) {
            if (m_voltSpin->isEnabled()) applyWheelKnobStep(KnobVoltScale, dir, we->modifiers());
            return true;
        }
        if (spin == m_vOffSpin) {
            if (m_vOffSpin->isEnabled()) applyWheelKnobStep(KnobVertOffset, dir, we->modifiers());
            return true;
        }
        if (spin == m_timeBaseSpin) {
            if (m_timeBaseSpin->isEnabled()) applyWheelKnobStep(KnobTimeScale, dir, we->modifiers());
            return true;
        }
        if (spin == m_hPosSpin) {
            if (m_hPosSpin->isEnabled()) applyWheelKnobStep(KnobHorizOffset, dir, we->modifiers());
            return true;
        }
        if (spin == m_trigLevelSpin) {
            if (m_trigLevelSpin->isEnabled()) applyWheelKnobStep(KnobTrigLevel, dir, we->modifiers());
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ScopeQuickBar::applyWheelKnobStep(KnobKind kind, int dir, Qt::KeyboardModifiers mods)
{
    if (dir == 0) return;
    const bool coarse = mods.testFlag(Qt::ShiftModifier);
    const bool fine = mods.testFlag(Qt::ControlModifier);

    switch (kind) {
    case KnobVoltScale: {
        const double cur = m_voltSpin->value();
        double next = cur;
        if (fine) next = qBound(m_voltSpin->minimum(), cur * (dir > 0 ? 1.05 : 1.0 / 1.05), m_voltSpin->maximum());
        else next = stepOneTwoFive(cur, coarse ? dir * 2 : dir, m_voltSpin->minimum(), m_voltSpin->maximum());
        m_voltSpin->setValue(next);
        break;
    }
    case KnobTimeScale: {
        const double cur = qMax(0.00001, m_timeBaseSpin->value());
        double next = cur;
        if (fine) next = qBound(m_timeBaseSpin->minimum(), cur * (dir > 0 ? 1.05 : 1.0 / 1.05), m_timeBaseSpin->maximum());
        else next = stepOneTwoFive(cur, coarse ? dir * 2 : dir, m_timeBaseSpin->minimum(), m_timeBaseSpin->maximum());
        updateTimeBaseSpinDecimals(m_timeBaseSpin, next, isSpinEditing(m_timeBaseSpin));
        m_timeBaseSpin->setValue(next);
        break;
    }
    case KnobVertOffset: {
        const double vdiv = qMax(0.001, m_voltSpin->value());
        const double factor = coarse ? 0.5 : (fine ? 0.02 : 0.1);
        const double next = m_vOffSpin->value() + double(dir) * factor * vdiv;
        m_vOffSpin->setValue(qBound(m_vOffSpin->minimum(), next, m_vOffSpin->maximum()));
        break;
    }
    case KnobHorizOffset: {
        const double tdiv = qMax(0.00001, m_timeBaseSpin->value());
        const double factor = coarse ? 1.0 : (fine ? 0.05 : 0.25);
        const double next = qBound(m_hPosSpin->minimum(), m_hPosSpin->value() + double(dir) * factor * tdiv, m_hPosSpin->maximum());
        updateHPosSpinDecimals(m_hPosSpin, tdiv, next, isSpinEditing(m_hPosSpin));
        m_hPosSpin->setValue(next);
        break;
    }
    case KnobTrigLevel: {
        const double scale = qMax(0.001, m_trigChVPerDiv);
        const double factor = coarse ? 0.5 : (fine ? 0.02 : 0.1);
        const double next = m_trigLevelSpin->value() + double(dir) * factor * scale;
        m_trigLevelSpin->setValue(qBound(m_trigLevelSpin->minimum(), next, m_trigLevelSpin->maximum()));
        break;
    }
    }
}

void ScopeQuickBar::setMode(ParameterPanel::Mode mode, bool triggered, bool archive)
{
    m_mode = mode;
    m_archive = archive;
    const bool live = (mode == ParameterPanel::Mode::Scope || mode == ParameterPanel::Mode::Recording);
    const bool recordReplay = (mode == ParameterPanel::Mode::RecordReplay);

    m_runBtn->setVisible(live);
    m_singleBtn->setVisible(live && triggered);
    m_fitViewBtn->setVisible(!live);
    m_autoBtn->setVisible(mode == ParameterPanel::Mode::Scope || !live);
    m_autoBtn->setText(live ? QStringLiteral("自动设置") : QStringLiteral("自动量程"));
    m_quickShotBtn->setVisible(true);

    if (m_exportRecordSelAct) m_exportRecordSelAct->setVisible(recordReplay);
    if (m_presetSepAct) m_presetSepAct->setVisible(live);
    for (QAction *act : m_presetActions) act->setVisible(live);

    setTriggerReferencePercent(m_trigRefPercent);
    updateRunButtonVisual();
    updateAcqBadgeVisual();
    refreshCompactHeight();
}

void ScopeQuickBar::updateAcqBadgeVisual()
{
    if (!m_acqBadgeLbl) return;
    const bool live = (m_mode == ParameterPanel::Mode::Scope || m_mode == ParameterPanel::Mode::Recording);
    QString badge = QStringLiteral("STOP");
    QString fg = QStringLiteral("#FF7A8A");
    QString bg = QStringLiteral("#2D131A");
    QString bd = QStringLiteral("#7A2C3B");

    if (!live) {
        badge = QStringLiteral("REPLAY");
        fg = QStringLiteral("#79DBFF");
        bg = QStringLiteral("#112638");
        bd = QStringLiteral("#2D6080");
    } else if (m_running) {
        if (m_rawTrigStateText == QStringLiteral("WAIT") || m_rawTrigStateText == QStringLiteral("等待触发")) {
            badge = m_singleArmed ? QStringLiteral("SINGLE") : QStringLiteral("WAIT");
            fg = QStringLiteral("#FFCB6B");
            bg = QStringLiteral("#302310");
            bd = QStringLiteral("#8A6220");
        } else if (m_rawTrigStateText == QStringLiteral("自动补采")) {
            badge = QStringLiteral("AUTO");
            fg = QStringLiteral("#7EE4FF");
            bg = QStringLiteral("#122B3B");
            bd = QStringLiteral("#2E7399");
        } else if (m_rawTrigStateText == QStringLiteral("TRIG") || m_rawTrigStateText == QStringLiteral("已触发") ||
                   m_rawTrigStateText == QStringLiteral("强制触发")) {
            badge = QStringLiteral("TRIG'D");
            fg = QStringLiteral("#4FF0A8");
            bg = QStringLiteral("#102E22");
            bd = QStringLiteral("#2B855E");
        } else {
            badge = m_archive ? QStringLiteral("REC") : QStringLiteral("RUN");
            fg = QStringLiteral("#4FF0A8");
            bg = QStringLiteral("#102E22");
            bd = QStringLiteral("#2B855E");
        }
    }

    const QString key = badge + QLatin1Char('|') + fg + QLatin1Char('|') + bg + QLatin1Char('|') + bd;
    if (m_lastBadgeKey == key) return;
    m_lastBadgeKey = key;
    m_acqBadgeLbl->setText(badge);
    m_acqBadgeLbl->setStyleSheet(QStringLiteral(
        "QLabel#quickAcqStatusBadge {"
        "  color:%1; background:%2; border:1px solid %3; border-radius:3px;"
        "  padding:0px 8px; font-family:\"Consolas\", monospace; font-size:12px; font-weight:bold;"
        "}")
        .arg(fg, bg, bd));
    emit acqBadgeChanged(badge, fg, bg, bd);
}

void ScopeQuickBar::updateRunButtonVisual()
{
    if (m_mode == ParameterPanel::Mode::Recording) {
        m_runBtn->setText(m_archive ? (m_running ? QStringLiteral("停止记录") : QStringLiteral("开始记录"))
                                    : (m_running ? QStringLiteral("停止采集") : QStringLiteral("开始采集")));
    } else {
        m_runBtn->setText(m_running ? QStringLiteral("停止") : QStringLiteral("运行"));
    }
    const QString targetName = m_running ? QStringLiteral("quickStopButton") : QStringLiteral("quickRunButton");
    if (m_runBtn->objectName() != targetName)
        m_runBtn->setObjectName(targetName);
    if (auto *runKey = dynamic_cast<HardwareKeyButton *>(m_runBtn)) {
        runKey->setTone(m_running ? HardwareKeyButton::Tone::Crimson : HardwareKeyButton::Tone::Emerald);
        runKey->update();
    }
    if (m_singleBtn) {
        m_singleBtn->setText(QStringLiteral("单次"));
        m_singleBtn->setProperty("armed", m_running && m_singleArmed);
        if (auto *singleKey = dynamic_cast<HardwareKeyButton *>(m_singleBtn))
            singleKey->setArmed(m_running && m_singleArmed);
        m_singleBtn->update();
    }
    updateAcqBadgeVisual();
}

void ScopeQuickBar::setRunning(bool running)
{
    if (m_running == running) return;
    m_running = running;
    if (!m_running) m_singleArmed = false;
    updateRunButtonVisual();
}

void ScopeQuickBar::setSingleEnabled(bool enabled)
{
    m_singleBtn->setEnabled(enabled);
}

void ScopeQuickBar::setSingleArmed(bool armed)
{
    if (m_singleArmed == armed) return;
    m_singleArmed = armed;
    updateRunButtonVisual();
}

void ScopeQuickBar::setTriggerReferencePercent(int percent)
{
    m_trigRefPercent = qBound(5, percent, 95);
    if (!m_resetT0Btn) return;
    const bool live = (m_mode == ParameterPanel::Mode::Scope || m_mode == ParameterPanel::Mode::Recording);
    if (!live) {
        m_resetT0Btn->setText(QStringLiteral("▼T0"));
        m_resetT0Btn->setToolTip(QStringLiteral("定位到 T0 / 记录起点"));
        return;
    }
    QString posDesc = QStringLiteral("居中 50%");
    if (m_trigRefPercent <= 20)
        posDesc = QStringLiteral("靠左 %1%").arg(m_trigRefPercent);
    else if (m_trigRefPercent >= 80)
        posDesc = QStringLiteral("靠右 %1%").arg(m_trigRefPercent);
    else
        posDesc = QStringLiteral("居中 %1%").arg(m_trigRefPercent);
    m_resetT0Btn->setText(QStringLiteral("▼T0"));
    m_resetT0Btn->setToolTip(QStringLiteral("对齐到触发参考点（当前设定：%1）").arg(posDesc));
}

void ScopeQuickBar::syncVertical(int focusCh,
                                 const QList<QPair<int, QPair<QString, QColor>>> &channels,
                                 const QString &unit,
                                 double vPerDiv,
                                 double offsetVal,
                                 bool perChannel)
{
    const bool prev = m_updating;
    m_updating = true;
    m_perChannel = perChannel;

    const bool comboPopupOpen = m_focusChCombo->view() && m_focusChCombo->view()->isVisible();
    if (!comboPopupOpen) {
        if (m_lastFocusChannels != channels) {
            m_lastFocusChannels = channels;
            m_focusChCombo->clear();
            for (const auto &entry : channels) {
                const int ch = entry.first;
                const QString &name = entry.second.first;
                const QColor &col = entry.second.second;
                m_focusChCombo->addItem(ScopeIcons::colorSwatch(col, 9), name, ch);
            }
        }
        int idx = m_focusChCombo->findData(focusCh);
        if (idx < 0 && m_focusChCombo->count() > 0) idx = 0;
        if (idx >= 0 && m_focusChCombo->currentIndex() != idx)
            m_focusChCombo->setCurrentIndex(idx);
    }

    m_focusChCombo->setEnabled(perChannel);
    if (m_vertModeBtn->isChecked() != perChannel)
        m_vertModeBtn->setChecked(perChannel);
    m_vertModeBtn->setText(perChannel ? QStringLiteral("叠加") : QStringLiteral("共轴"));

    const QString u = unit.trimmed().isEmpty() ? QStringLiteral("V") : unit.trimmed();
    syncSpinValueSafely(m_voltSpin, vPerDiv,
                        qobject_cast<SiDoubleSpinBox *>(m_voltSpin) ? u : QStringLiteral(" %1/div").arg(u));
    syncSpinValueSafely(m_vOffSpin, offsetVal,
                        qobject_cast<SiDoubleSpinBox *>(m_vOffSpin) ? u : QStringLiteral(" %1").arg(u));

    m_updating = prev;
}

void ScopeQuickBar::syncHorizontal(double timeScaleMs, double timeOffsetMs, bool zoomEnabled, double zoomFactor)
{
    const bool prev = m_updating;
    m_updating = true;
    if (!isSpinEditing(m_timeBaseSpin))
        updateTimeBaseSpinDecimals(m_timeBaseSpin, timeScaleMs, false);
    syncSpinValueSafely(m_timeBaseSpin, timeScaleMs);
    if (!isSpinEditing(m_hPosSpin))
        updateHPosSpinDecimals(m_hPosSpin, timeScaleMs, timeOffsetMs, false);
    syncSpinValueSafely(m_hPosSpin, timeOffsetMs);
    if (m_zoomBtn->isChecked() != zoomEnabled)
        m_zoomBtn->setChecked(zoomEnabled);
    m_zoomBtn->setText(zoomEnabled ? QStringLiteral("×%1").arg(zoomFactor, 0, 'f', 1)
                                   : QStringLiteral("Zoom"));
    m_updating = prev;
}

void ScopeQuickBar::setTriggerChannelCount(int count)
{
    const int clamped = qBound(1, count, int(WD6522_CHANNEL_COUNT));
    if (m_trigFlyout) m_trigFlyout->setTriggerChannelCount(clamped);
    if (m_trigSourceIndex >= clamped) {
        m_trigSourceIndex = clamped - 1;
        updateTrigCapsuleSummary();
    }
}

void ScopeQuickBar::updateTrigCapsuleSummary()
{
    const QString srcStr = QStringLiteral("CH%1").arg(qBound(0, m_trigSourceIndex, int(WD6522_CHANNEL_COUNT) - 1));
    QString desc;
    if (m_trigModeIndex == 0) {
        desc = QStringLiteral("● 软件 ▾");
    } else if (m_trigModeIndex == 1) {
        const QString edge = (m_trigEdgeIndex == 1) ? QStringLiteral("↓") : QStringLiteral("↑");
        desc = QStringLiteral("● 边沿 %1 %2 ▾").arg(srcStr, edge);
    } else {
        const QString pol = (m_trigEdgeIndex == 1) ? QStringLiteral("−脉") : QStringLiteral("+脉");
        desc = QStringLiteral("● 脉宽 %1 %2 ▾").arg(srcStr, pol);
    }
    if (m_trigCapsuleBtn->text() != desc)
        m_trigCapsuleBtn->setText(desc);
    if (m_lastTrigCapsuleColor != m_trigStateColor) {
        m_lastTrigCapsuleColor = m_trigStateColor;
        m_trigCapsuleBtn->setStyleSheet(QStringLiteral(
            "QPushButton#quickTrigCapsuleBtn { background:#182230; color:%1; border:1px solid #35475E;"
            " border-radius:2px; padding:0px 7px; font-size:11px; font-weight:bold; }"
            "QPushButton#quickTrigCapsuleBtn:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
            "QPushButton#quickTrigCapsuleBtn:disabled { background:#101620; color:#5E6D80; border-color:#232F3F; }")
            .arg(m_trigStateColor));
    }
}

void ScopeQuickBar::syncTrigger(int mode, int source, int edge, double level,
                                double pulseMinUs, double pulseMaxUs, double trigChVPerDiv)
{
    const bool prev = m_updating;
    m_updating = true;
    m_trigModeIndex = qBound(0, mode, 2);
    m_trigSourceIndex = qBound(0, source, int(WD6522_CHANNEL_COUNT) - 1);
    m_trigEdgeIndex = qBound(0, edge, 1);
    m_trigChVPerDiv = qMax(0.001, trigChVPerDiv);

    const bool chanTrig = (m_trigModeIndex > 0);
    m_trigLevelSpin->setVisible(chanTrig);
    m_halfLevelBtn->setVisible(chanTrig);
    if (QWidget *lDown = findChild<QPushButton *>(QStringLiteral("quickTrigLevelDownBtn")))
        lDown->setVisible(chanTrig);
    if (QWidget *lUp = findChild<QPushButton *>(QStringLiteral("quickTrigLevelUpBtn")))
        lUp->setVisible(chanTrig);
    syncSpinValueSafely(m_trigLevelSpin, level);

    if (m_trigFlyout)
        m_trigFlyout->syncTriggerUi(m_trigModeIndex, m_trigSourceIndex, m_trigEdgeIndex, pulseMinUs, pulseMaxUs);
    updateTrigCapsuleSummary();
    m_updating = prev;
    refreshCompactHeight();
}

void ScopeQuickBar::setTriggerConfiguration(bool locked, const QString &hint)
{
    m_trigLevelSpin->setEnabled(!locked);
    m_halfLevelBtn->setEnabled(!locked);
    if (QWidget *lDown = findChild<QPushButton *>(QStringLiteral("quickTrigLevelDownBtn")))
        lDown->setEnabled(!locked);
    if (QWidget *lUp = findChild<QPushButton *>(QStringLiteral("quickTrigLevelUpBtn")))
        lUp->setEnabled(!locked);
    if (m_trigFlyout)
        m_trigFlyout->setTriggerConfiguration(locked, hint);
}

void ScopeQuickBar::setTriggerPolicy(bool automatic, bool available)
{
    if (m_trigFlyout)
        m_trigFlyout->setTriggerPolicy(automatic, available);
}

void ScopeQuickBar::setForceTriggerAvailable(bool visible, bool enabled, const QString &hint)
{
    if (m_trigFlyout)
        m_trigFlyout->setForceTriggerAvailable(visible, enabled, hint);
}

void ScopeQuickBar::setTrigStateText(const QString &text)
{
    m_rawTrigStateText = text.trimmed();
    QString status = m_rawTrigStateText;
    if (status.isEmpty()) status = QStringLiteral("空闲");
    QString color = QStringLiteral("#B0C4DE");
    if (text == QStringLiteral("WAIT") || text == QStringLiteral("等待触发")) {
        status = QStringLiteral("等待触发");
        color = QStringLiteral("#F6BF72");
    } else if (text == QStringLiteral("自动补采")) {
        status = QStringLiteral("自动补采");
        color = QStringLiteral("#F6BF72");
    } else if (text == QStringLiteral("TRIG") || text == QStringLiteral("已触发")) {
        status = QStringLiteral("已触发");
        color = QStringLiteral("#79D6B2");
    } else if (text == QStringLiteral("软件触发") || text == QStringLiteral("强制触发")) {
        status = text;
        color = QStringLiteral("#79D6B2");
    } else if (text == QStringLiteral("STOP") || text == QStringLiteral("已停止")) {
        status = QStringLiteral("已停止");
    }
    m_trigStateColor = color;
    updateTrigCapsuleSummary();
    updateAcqBadgeVisual();
    if (m_trigFlyout)
        m_trigFlyout->setTrigStateText(status, color);
}

void ScopeQuickBar::syncCursorMode(int mode)
{
    const bool prev = m_updating;
    m_updating = true;
    const int m = qBound(0, mode, 4);
    m_cursorBtns[m]->setChecked(true);
    const bool active = (m != 0);
    m_cursorPullBtn->setEnabled(active);
    m_updating = prev;
}

void ScopeQuickBar::showTriggerFlyoutAt(const QRect &globalAnchorRect)
{
    if (!m_trigFlyout) return;
    if (m_trigFlyout->isVisible()) {
        m_trigFlyout->hide();
        return;
    }
    m_trigFlyout->adjustSize();
    QPoint pos = globalAnchorRect.bottomLeft() + QPoint(0, 4);
    if (QScreen *scr = QApplication::screenAt(globalAnchorRect.center())) {
        const QRect avail = scr->availableGeometry();
        if (pos.x() + m_trigFlyout->width() > avail.right() - 4)
            pos.setX(qMax(avail.left() + 4, avail.right() - m_trigFlyout->width() - 4));
        if (pos.y() + m_trigFlyout->height() > avail.bottom() - 4)
            pos.setY(qMax(avail.top() + 4, globalAnchorRect.top() - m_trigFlyout->height() - 4));
    }
    m_trigFlyout->move(pos);
    m_trigFlyout->show();
    m_trigFlyout->raise();
}

void ScopeQuickBar::showTriggerFlyout()
{
    if (!m_trigCapsuleBtn) return;
    const QRect anchor(m_trigCapsuleBtn->mapToGlobal(QPoint(0, 0)), m_trigCapsuleBtn->size());
    showTriggerFlyoutAt(anchor);
}

void ScopeQuickBar::setCompactVerticalMode(bool compact)
{
    if (m_compactVertical == compact) {
        if (compact) refreshCompactHeight();
        return;
    }
    m_compactVertical = compact;
    if (m_compactVertical) {
        refreshCompactHeight();
    } else {
        setMinimumHeight(0);
        setMaximumHeight(QWIDGETSIZE_MAX);
        updateGeometry();
    }
}

void ScopeQuickBar::applyCompactHeight(int h)
{
    if (!m_compactVertical || h <= 0) return;
    if (minimumHeight() != h || maximumHeight() != h) {
        setMinimumHeight(h);
        setMaximumHeight(h);
        updateGeometry();
        emit compactHeightChanged(h);
    }
}

void ScopeQuickBar::refreshCompactHeight()
{
    if (!m_compactVertical || !layout()) return;
    const int w = width();
    if (w <= 0) return;
    applyCompactHeight(layout()->heightForWidth(w));
}

void ScopeQuickBar::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    refreshCompactHeight();
}

void ScopeQuickBar::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    refreshCompactHeight();
}

// ============================================================================
// AxisScaleFlyoutPopup：点击绘图区顶部 H / V 共轴胶囊弹出的精准数值设置浮层
// ============================================================================
double AxisScaleFlyoutPopup::stepOneTwoFive(double current, int steps, double minVal, double maxVal)
{
    if (steps == 0) return qBound(minVal, current, maxVal);
    static constexpr double kMantissas[3] = {1.0, 2.0, 5.0};
    double val = qBound(minVal, current > 0.0 ? current : minVal, maxVal);
    const int dir = (steps > 0) ? 1 : -1;
    const int count = qAbs(steps);
    for (int s = 0; s < count; ++s) {
        const double exp10 = std::floor(std::log10(val) + 1e-12);
        const double base = std::pow(10.0, exp10);
        const double norm = val / base;
        int idx = 0;
        if (dir > 0) {
            if (norm < 1.0 - 1e-6) idx = 0;
            else if (norm < 2.0 - 1e-6) idx = 1;
            else if (norm < 5.0 - 1e-6) idx = 2;
            else { idx = 0; val = base * 10.0; continue; }
            val = kMantissas[idx] * base;
        } else {
            if (norm > 5.0 + 1e-6) idx = 2;
            else if (norm > 2.0 + 1e-6) idx = 1;
            else if (norm > 1.0 + 1e-6) idx = 0;
            else { val = 5.0 * base / 10.0; continue; }
            val = kMantissas[idx] * base;
        }
    }
    return qBound(minVal, val, maxVal);
}

double AxisScaleFlyoutPopup::unitMultiplierMs(int unitIdx)
{
    switch (qBound(0, unitIdx, 3)) {
    case 0: return 1e-6;   // ns -> ms
    case 1: return 1e-3;   // µs -> ms
    case 2: return 1.0;    // ms -> ms
    case 3: return 1000.0; // s  -> ms
    default: return 1.0;
    }
}

void AxisScaleFlyoutPopup::splitTimeMs(double ms, double &outVal, int &outUnitIdx, int fallbackUnitIdx)
{
    const double mag = std::fabs(ms);
    if (mag < 1e-12) {
        outUnitIdx = qBound(0, fallbackUnitIdx, 3);
        outVal = 0.0;
        return;
    }
    if (mag < 1e-3) {
        outUnitIdx = 0;
        outVal = ms * 1e6;
    } else if (mag < 1.0) {
        outUnitIdx = 1;
        outVal = ms * 1e3;
    } else if (mag < 1000.0) {
        outUnitIdx = 2;
        outVal = ms;
    } else {
        outUnitIdx = 3;
        outVal = ms / 1000.0;
    }
}

AxisScaleFlyoutPopup::AxisScaleFlyoutPopup(QWidget *parent)
    : QFrame(parent, Qt::Popup | Qt::FramelessWindowHint)
{
    setObjectName(QStringLiteral("axisScaleFlyoutPopup"));
    setFrameShape(QFrame::StyledPanel);
    setMinimumWidth(332);
    setStyleSheet(QStringLiteral(
        "QFrame#axisScaleFlyoutPopup { background:#0F1824; border:1px solid #38BDF8; border-radius:6px; }"
        "QFrame#axisScaleFlyoutPopup QLabel { background:transparent; color:#C4D9EC; font-size:11px; }"
        "QFrame#axisScaleFlyoutPopup QDoubleSpinBox { background:#070C14; color:#EAF6FC;"
        " border:1px solid #2C4058; border-radius:3px; padding:1px 6px; min-height:24px;"
        " font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:12px; font-weight:bold; }"
        "QFrame#axisScaleFlyoutPopup QDoubleSpinBox:focus { border-color:#38BDF8; }"
        "QFrame#axisScaleFlyoutPopup QComboBox { combobox-popup:0; background:#101B2A; color:#DCE7F3;"
        " border:1px solid #2C4058; border-radius:3px; padding:1px 6px; min-height:24px; font-size:11px; }"
        "QFrame#axisScaleFlyoutPopup QComboBox:hover { border-color:#38BDF8; }"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 11);
    root->setSpacing(8);

    const QString stepBtnCss = QStringLiteral(
        "QPushButton { background:#132032; color:#CFE4F7; border:1px solid #2C4561;"
        " border-radius:3px; padding:0px; font-size:12px; font-weight:bold; min-width:24px; max-width:24px; min-height:24px; max-height:24px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#FFFFFF; background:#1A324B; }"
        "QPushButton:pressed { background:#164E63; }");
    const QString chipBtnCss = QStringLiteral(
        "QPushButton { background:#0B131F; color:#8FA8C2; border:1px solid #22354A;"
        " border-radius:3px; padding:2px 6px; font-size:10px; font-family:\"Consolas\", monospace; min-height:18px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#E0F4FF; background:#13283D; }");
    const QString zeroBtnCss = QStringLiteral(
        "QPushButton { background:#132032; color:#F5C970; border:1px solid #4A3D28;"
        " border-radius:3px; padding:0px 8px; font-size:11px; font-weight:bold; min-height:24px; max-height:24px; }"
        "QPushButton:hover { border-color:#F59E0B; background:#231D14; color:#FDE68A; }");

    // 标题行
    auto *hdrRow = new QHBoxLayout;
    hdrRow->setContentsMargins(0, 0, 0, 0);
    auto *titleLbl = new QLabel(QStringLiteral("刻度与位移设置"), this);
    titleLbl->setStyleSheet(QStringLiteral("color:#EAF6FC; font-size:12px; font-weight:bold;"));
    m_modeBadge = new QLabel(QStringLiteral("共轴全屏"), this);
    m_modeBadge->setStyleSheet(QStringLiteral(
        "color:#6EE7B7; background:#0B2620; border:1px solid #1F6B56; border-radius:3px; padding:1px 6px; font-size:10px; font-weight:bold;"));
    hdrRow->addWidget(titleLbl);
    hdrRow->addStretch(1);
    hdrRow->addWidget(m_modeBadge);
    root->addLayout(hdrRow);

    // 1. 水平区（H/div 与 H 位移）
    auto *hTitle = new QLabel(QStringLiteral("水平时基与位移"), this);
    hTitle->setStyleSheet(QStringLiteral("color:#7DD3FC; font-size:11px; font-weight:bold;"));
    root->addWidget(hTitle);

    auto *hForm = new QFormLayout;
    hForm->setContentsMargins(0, 0, 0, 0);
    hForm->setHorizontalSpacing(8);
    hForm->setVerticalSpacing(6);

    auto *hDivRow = new QHBoxLayout;
    hDivRow->setContentsMargins(0, 0, 0, 0);
    hDivRow->setSpacing(4);
    auto *hMinus = new QPushButton(QStringLiteral("−"), this);
    hMinus->setStyleSheet(stepBtnCss);
    hMinus->setCursor(Qt::PointingHandCursor);
    m_hDivSpin = new QDoubleSpinBox(this);
    m_hDivSpin->setObjectName(QStringLiteral("axisFlyoutTimeBaseSpin"));
    m_hDivSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_hDivSpin->setRange(0.001, 1000000.0);
    m_hDivSpin->setDecimals(3);
    m_hDivSpin->setAlignment(Qt::AlignRight);
    m_hDivSpin->setKeyboardTracking(false);
    m_hDivUnit = new QComboBox(this);
    m_hDivUnit->setObjectName(QStringLiteral("axisFlyoutTimeBaseUnit"));
    m_hDivUnit->addItems({QStringLiteral("ns/div"), QStringLiteral("µs/div"),
                          QStringLiteral("ms/div"), QStringLiteral("s/div")});
    m_hDivUnit->setCurrentIndex(2);
    m_hDivUnit->setFixedWidth(68);
    auto *hPlus = new QPushButton(QStringLiteral("+"), this);
    hPlus->setStyleSheet(stepBtnCss);
    hPlus->setCursor(Qt::PointingHandCursor);
    hDivRow->addWidget(hMinus);
    hDivRow->addWidget(m_hDivSpin, 1);
    hDivRow->addWidget(m_hDivUnit);
    hDivRow->addWidget(hPlus);
    hForm->addRow(QStringLiteral("水平时基"), hDivRow);

    auto *hPresets = new QHBoxLayout;
    hPresets->setContentsMargins(0, 0, 0, 0);
    hPresets->setSpacing(4);
    const struct { const char *lbl; double ms; } kHPresets[] = {
        {"1µs", 0.001}, {"10µs", 0.01}, {"100µs", 0.1},
        {"1ms", 1.0}, {"10ms", 10.0}, {"100ms", 100.0}
    };
    for (const auto &pr : kHPresets) {
        auto *pb = new QPushButton(QString::fromUtf8(pr.lbl), this);
        pb->setStyleSheet(chipBtnCss);
        pb->setCursor(Qt::PointingHandCursor);
        connect(pb, &QPushButton::clicked, this, [this, ms = pr.ms]() {
            m_timeScaleMs = ms;
            emit timeBaseChanged(ms);
        });
        hPresets->addWidget(pb, 1);
    }
    hForm->addRow(QString(), hPresets);

    auto *hPosRow = new QHBoxLayout;
    hPosRow->setContentsMargins(0, 0, 0, 0);
    hPosRow->setSpacing(4);
    auto *hLeft = new QPushButton(QStringLiteral("◀"), this);
    hLeft->setStyleSheet(stepBtnCss);
    hLeft->setCursor(Qt::PointingHandCursor);
    m_hPosSpin = new QDoubleSpinBox(this);
    m_hPosSpin->setObjectName(QStringLiteral("axisFlyoutHPosSpin"));
    m_hPosSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_hPosSpin->setRange(-1000000.0, 1000000.0);
    m_hPosSpin->setDecimals(3);
    m_hPosSpin->setAlignment(Qt::AlignRight);
    m_hPosSpin->setKeyboardTracking(false);
    m_hPosUnit = new QComboBox(this);
    m_hPosUnit->setObjectName(QStringLiteral("axisFlyoutHPosUnit"));
    m_hPosUnit->addItems({QStringLiteral("ns"), QStringLiteral("µs"),
                          QStringLiteral("ms"), QStringLiteral("s")});
    m_hPosUnit->setCurrentIndex(2);
    m_hPosUnit->setFixedWidth(54);
    auto *hRight = new QPushButton(QStringLiteral("▶"), this);
    hRight->setStyleSheet(stepBtnCss);
    hRight->setCursor(Qt::PointingHandCursor);
    auto *hZero = new QPushButton(QStringLiteral("归零"), this);
    hZero->setObjectName(QStringLiteral("axisFlyoutHPosZeroBtn"));
    hZero->setStyleSheet(zeroBtnCss);
    hZero->setCursor(Qt::PointingHandCursor);
    hZero->setToolTip(QStringLiteral("将水平位移归零并对齐触发参考位 T0"));
    hPosRow->addWidget(hLeft);
    hPosRow->addWidget(m_hPosSpin, 1);
    hPosRow->addWidget(m_hPosUnit);
    hPosRow->addWidget(hRight);
    hPosRow->addWidget(hZero);
    hForm->addRow(QStringLiteral("水平位移"), hPosRow);
    root->addLayout(hForm);

    auto *sep = new QFrame(this);
    sep->setFrameShape(QFrame::HLine);
    sep->setStyleSheet(QStringLiteral("background:#1E3146; max-height:1px; border:none;"));
    root->addWidget(sep);

    // 2. 垂直区（共轴统一垂直 或 叠加焦点通道垂直）
    m_vertSectionLbl = new QLabel(QStringLiteral("共轴垂直刻度（全屏统一）"), this);
    m_vertSectionLbl->setStyleSheet(QStringLiteral("color:#6EE7B7; font-size:11px; font-weight:bold;"));
    root->addWidget(m_vertSectionLbl);

    auto *vForm = new QFormLayout;
    vForm->setContentsMargins(0, 0, 0, 0);
    vForm->setHorizontalSpacing(8);
    vForm->setVerticalSpacing(6);

    auto *vDivRow = new QHBoxLayout;
    vDivRow->setContentsMargins(0, 0, 0, 0);
    vDivRow->setSpacing(4);
    auto *vMinus = new QPushButton(QStringLiteral("−"), this);
    vMinus->setStyleSheet(stepBtnCss);
    vMinus->setCursor(Qt::PointingHandCursor);
    m_vDivSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QStringLiteral("/div"), true, this);
    m_vDivSpin->setObjectName(QStringLiteral("axisFlyoutVoltDivSpin"));
    m_vDivSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_vDivSpin->setRange(0.001, 1000000.0);
    m_vDivSpin->setAlignment(Qt::AlignRight);
    m_vDivSpin->setKeyboardTracking(false);
    m_vDivSpin->setToolTip(QStringLiteral("支持直输 SI 单位（如 20m、500mV、2V）按回车生效"));
    auto *vPlus = new QPushButton(QStringLiteral("+"), this);
    vPlus->setStyleSheet(stepBtnCss);
    vPlus->setCursor(Qt::PointingHandCursor);
    vDivRow->addWidget(vMinus);
    vDivRow->addWidget(m_vDivSpin, 1);
    vDivRow->addWidget(vPlus);
    vForm->addRow(QStringLiteral("垂直档位"), vDivRow);

    auto *vPresets = new QHBoxLayout;
    vPresets->setContentsMargins(0, 0, 0, 0);
    vPresets->setSpacing(4);
    const struct { const char *lbl; double v; } kVPresets[] = {
        {"50mV", 0.05}, {"100mV", 0.1}, {"500mV", 0.5},
        {"1V", 1.0}, {"2V", 2.0}, {"5V", 5.0}
    };
    for (const auto &pr : kVPresets) {
        auto *pb = new QPushButton(QString::fromUtf8(pr.lbl), this);
        pb->setStyleSheet(chipBtnCss);
        pb->setCursor(Qt::PointingHandCursor);
        connect(pb, &QPushButton::clicked, this, [this, v = pr.v]() {
            m_vPerDiv = v;
            emit verticalScaleChanged(v);
        });
        vPresets->addWidget(pb, 1);
    }
    vForm->addRow(QString(), vPresets);

    auto *vOffRow = new QHBoxLayout;
    vOffRow->setContentsMargins(0, 0, 0, 0);
    vOffRow->setSpacing(4);
    m_vOffSpin = new SiDoubleSpinBox(1.0, QStringLiteral("V"), QString(), false, this);
    m_vOffSpin->setObjectName(QStringLiteral("axisFlyoutVOffSpin"));
    m_vOffSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_vOffSpin->setRange(-1000000.0, 1000000.0);
    m_vOffSpin->setAlignment(Qt::AlignRight);
    m_vOffSpin->setKeyboardTracking(false);
    m_vOffSpin->setToolTip(QStringLiteral("支持直输 SI 单位（如 -250m、1.65V）按回车生效"));
    auto *vZero = new QPushButton(QStringLiteral("归零"), this);
    vZero->setObjectName(QStringLiteral("axisFlyoutVOffZeroBtn"));
    vZero->setStyleSheet(zeroBtnCss);
    vZero->setCursor(Qt::PointingHandCursor);
    vOffRow->addWidget(m_vOffSpin, 1);
    vOffRow->addWidget(vZero);
    vForm->addRow(QStringLiteral("垂直偏置"), vOffRow);
    root->addLayout(vForm);

    connect(hMinus, &QPushButton::clicked, this, [this]() {
        const double next = stepOneTwoFive(m_timeScaleMs, -1, 0.00001, 1000000.0);
        m_timeScaleMs = next;
        emit timeBaseChanged(next);
    });
    connect(hPlus, &QPushButton::clicked, this, [this]() {
        const double next = stepOneTwoFive(m_timeScaleMs, +1, 0.00001, 1000000.0);
        m_timeScaleMs = next;
        emit timeBaseChanged(next);
    });
    connect(m_hDivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double) {
        if (!m_updating) emitTimeBaseFromUi();
    });
    connect(m_hDivUnit, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (!m_updating) emitTimeBaseFromUi();
    });

    connect(hLeft, &QPushButton::clicked, this, [this]() {
        const double next = m_hPosMs - 0.25 * m_timeScaleMs;
        m_hPosMs = next;
        emit horizontalOffsetChanged(next);
    });
    connect(hRight, &QPushButton::clicked, this, [this]() {
        const double next = m_hPosMs + 0.25 * m_timeScaleMs;
        m_hPosMs = next;
        emit horizontalOffsetChanged(next);
    });
    connect(hZero, &QPushButton::clicked, this, [this]() {
        m_hPosMs = 0.0;
        emit resetT0Requested();
    });
    connect(m_hPosSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double) {
        if (!m_updating) emitHorizontalOffsetFromUi();
    });
    connect(m_hPosUnit, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (!m_updating) emitHorizontalOffsetFromUi();
    });

    connect(vMinus, &QPushButton::clicked, this, [this]() {
        const double next = stepOneTwoFive(m_vPerDiv, -1, 0.001, 1000000.0);
        m_vPerDiv = next;
        emit verticalScaleChanged(next);
    });
    connect(vPlus, &QPushButton::clicked, this, [this]() {
        const double next = stepOneTwoFive(m_vPerDiv, +1, 0.001, 1000000.0);
        m_vPerDiv = next;
        emit verticalScaleChanged(next);
    });
    connect(m_vDivSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_updating) {
            m_vPerDiv = v;
            emit verticalScaleChanged(v);
        }
    });
    connect(m_vOffSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double v) {
        if (!m_updating) {
            m_vOffVal = v;
            emit verticalOffsetChanged(v);
        }
    });
    connect(vZero, &QPushButton::clicked, this, [this]() {
        m_vOffVal = 0.0;
        if (m_vOffSpin) {
            const QSignalBlocker blk(m_vOffSpin);
            m_vOffSpin->setValue(0.0);
        }
        emit verticalOffsetChanged(0.0);
    });
}

void AxisScaleFlyoutPopup::emitTimeBaseFromUi()
{
    const double ms = qBound(0.00001, m_hDivSpin->value() * unitMultiplierMs(m_hDivUnit->currentIndex()), 1000000.0);
    m_timeScaleMs = ms;
    emit timeBaseChanged(ms);
}

void AxisScaleFlyoutPopup::emitHorizontalOffsetFromUi()
{
    const double ms = m_hPosSpin->value() * unitMultiplierMs(m_hPosUnit->currentIndex());
    m_hPosMs = ms;
    emit horizontalOffsetChanged(ms);
}

void AxisScaleFlyoutPopup::syncValues(double timeScaleMs, double hPosMs,
                                      double vPerDiv, double vOffsetVal,
                                      bool perChannel,
                                      const QString &vertTargetLabel,
                                      const QString &vertUnit)
{
    const bool prev = m_updating;
    m_updating = true;
    m_perChannel = perChannel;
    m_timeScaleMs = timeScaleMs;
    m_hPosMs = hPosMs;
    m_vPerDiv = vPerDiv;
    m_vOffVal = vOffsetVal;
    m_vertUnit = vertUnit.isEmpty() ? QStringLiteral("V") : vertUnit;

    if (!perChannel) {
        m_modeBadge->setText(QStringLiteral("共轴全屏"));
        m_modeBadge->setStyleSheet(QStringLiteral(
            "color:#6EE7B7; background:#0B2620; border:1px solid #1F6B56; border-radius:3px; padding:1px 6px; font-size:10px; font-weight:bold;"));
        m_vertSectionLbl->setText(QStringLiteral("共轴垂直刻度（全屏统一）"));
        m_vertSectionLbl->setStyleSheet(QStringLiteral("color:#6EE7B7; font-size:11px; font-weight:bold;"));
    } else {
        m_modeBadge->setText(QStringLiteral("叠加 · %1").arg(vertTargetLabel));
        m_modeBadge->setStyleSheet(QStringLiteral(
            "color:#7DD3FC; background:#0E2133; border:1px solid #225B7D; border-radius:3px; padding:1px 6px; font-size:10px; font-weight:bold;"));
        m_vertSectionLbl->setText(QStringLiteral("焦点通道垂直刻度（%1）").arg(vertTargetLabel));
        m_vertSectionLbl->setStyleSheet(QStringLiteral("color:#7DD3FC; font-size:11px; font-weight:bold;"));
    }

    int hUnit = 2;
    double hVal = timeScaleMs;
    splitTimeMs(timeScaleMs, hVal, hUnit, 2);
    if (!m_hDivSpin->hasFocus() && !m_hDivUnit->hasFocus()) {
        m_hDivUnit->setCurrentIndex(hUnit);
        m_hDivSpin->setValue(hVal);
    }

    int posUnit = hUnit;
    double posVal = hPosMs;
    splitTimeMs(hPosMs, posVal, posUnit, hUnit);
    if (!m_hPosSpin->hasFocus() && !m_hPosUnit->hasFocus()) {
        m_hPosUnit->setCurrentIndex(posUnit);
        m_hPosSpin->setValue(posVal);
    }

    if (!m_vDivSpin->hasFocus()) {
        if (auto *si = qobject_cast<SiDoubleSpinBox *>(m_vDivSpin))
            si->setBaseUnitSymbol(m_vertUnit);
        else if (m_vDivSpin->suffix() != QStringLiteral(" %1/div").arg(m_vertUnit))
            m_vDivSpin->setSuffix(QStringLiteral(" %1/div").arg(m_vertUnit));
        m_vDivSpin->setValue(vPerDiv);
    }
    if (!m_vOffSpin->hasFocus()) {
        if (auto *si = qobject_cast<SiDoubleSpinBox *>(m_vOffSpin))
            si->setBaseUnitSymbol(m_vertUnit);
        else if (m_vOffSpin->suffix() != QStringLiteral(" %1").arg(m_vertUnit))
            m_vOffSpin->setSuffix(QStringLiteral(" %1").arg(m_vertUnit));
        m_vOffSpin->setValue(vOffsetVal);
    }

    m_updating = prev;
}

void AxisScaleFlyoutPopup::focusField(bool focusVertical)
{
    QDoubleSpinBox *target = focusVertical ? m_vDivSpin : m_hDivSpin;
    if (!target) return;
    target->setFocus(Qt::PopupFocusReason);
    target->selectAll();
}
