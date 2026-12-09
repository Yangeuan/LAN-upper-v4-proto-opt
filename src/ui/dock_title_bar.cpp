#include "dock_title_bar.h"
#include "scope_icons.h"

#include <QBoxLayout>
#include <QDockWidget>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QToolButton>

DockTitleBar::DockTitleBar(QDockWidget *dock, const QString &title, QWidget *parent)
    : QWidget(parent), m_dock(dock)
{
    setObjectName(QStringLiteral("dockTitleBar"));
    setFixedHeight(28);
    setAttribute(Qt::WA_StyledBackground, true);

    m_layout = new QBoxLayout(QBoxLayout::LeftToRight, this);
    m_layout->setContentsMargins(8, 3, 6, 3);
    m_layout->setSpacing(4);

    m_gripLabel = new QLabel(this);
    m_gripLabel->setObjectName(QStringLiteral("dockDragGrip"));
    m_gripLabel->setFixedWidth(12);
    m_gripLabel->setAlignment(Qt::AlignCenter);
    m_gripLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_layout->addWidget(m_gripLabel);

    m_titleLabel = new QLabel(title, this);
    m_titleLabel->setStyleSheet(QStringLiteral("color:#DCE7F3; font-weight:600; font-size:12px; background:transparent; border:none;"));
    m_titleLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_layout->addWidget(m_titleLabel, 1);

    m_pinBtn = new QToolButton(this);
    m_pinBtn->setObjectName(QStringLiteral("dockPinBtn"));
    m_pinBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Pin, QColor(0x8F, 0xA6, 0xBF), 13));
    m_pinBtn->setIconSize(QSize(13, 13));
    m_pinBtn->setCheckable(true);
    m_pinBtn->setFixedSize(22, 20);
    m_pinBtn->setCursor(Qt::PointingHandCursor);
    m_pinBtn->setToolTip(QStringLiteral("固定窗口位置（禁止拖动）"));
    connect(m_pinBtn, &QToolButton::toggled, this, [this](bool on) {
        setPinned(on);
    });
    m_layout->addWidget(m_pinBtn);

    m_floatBtn = new QToolButton(this);
    m_floatBtn->setObjectName(QStringLiteral("dockFloatBtn"));
    m_floatBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::FloatWindow, QColor(0x8F, 0xA6, 0xBF), 13));
    m_floatBtn->setIconSize(QSize(13, 13));
    m_floatBtn->setFixedSize(22, 20);
    m_floatBtn->setCursor(Qt::PointingHandCursor);
    m_floatBtn->setToolTip(QStringLiteral("独立浮窗 / 停靠回主窗"));
    connect(m_floatBtn, &QToolButton::clicked, this, [this]() {
        if (!m_dock) return;
        if (m_pinned) setPinned(false);
        m_dock->setFloating(!m_dock->isFloating());
    });
    m_layout->addWidget(m_floatBtn);

    m_closeBtn = new QToolButton(this);
    m_closeBtn->setObjectName(QStringLiteral("dockCloseBtn"));
    m_closeBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Close, QColor(0x8F, 0xA6, 0xBF), 13));
    m_closeBtn->setIconSize(QSize(13, 13));
    m_closeBtn->setFixedSize(22, 20);
    m_closeBtn->setCursor(Qt::PointingHandCursor);
    m_closeBtn->setToolTip(QStringLiteral("关闭窗口（可在顶部「视图」菜单重新打开）"));
    connect(m_closeBtn, &QToolButton::clicked, this, [this]() {
        if (m_dock) m_dock->close();
    });
    m_layout->addWidget(m_closeBtn);

    updateDragCue();
    if (m_dock) {
        connect(m_dock, &QDockWidget::topLevelChanged, this, &DockTitleBar::updateFloatingVisual);
        updateFloatingVisual(m_dock->isFloating());
    }
}

void DockTitleBar::setVerticalRibbonMode(bool vertical)
{
    if (m_verticalRibbon == vertical) return;
    m_verticalRibbon = vertical;
    if (vertical) {
        setMinimumHeight(0);
        setMaximumHeight(QWIDGETSIZE_MAX);
        setFixedWidth(14);
        m_layout->setDirection(QBoxLayout::TopToBottom);
        m_layout->setContentsMargins(0, 3, 0, 3);
        m_layout->setSpacing(1);
        m_layout->setStretch(0, 1);
        m_titleLabel->hide();
        m_pinBtn->hide();
        m_floatBtn->hide();
        m_closeBtn->hide();

    } else {
        setMinimumWidth(0);
        setMaximumWidth(QWIDGETSIZE_MAX);
        setFixedHeight(28);
        m_layout->setDirection(QBoxLayout::LeftToRight);
        m_layout->setContentsMargins(8, 3, 6, 3);
        m_layout->setSpacing(4);
        m_layout->setStretch(0, 0);
        m_titleLabel->show();
        m_pinBtn->show();
        m_floatBtn->show();
        m_closeBtn->show();
    }
    updateDragCue();
    updateGeometry();
}

void DockTitleBar::setTitle(const QString &title)
{
    if (m_titleLabel) m_titleLabel->setText(title);
}

QString DockTitleBar::title() const
{
    return m_titleLabel ? m_titleLabel->text() : QString();
}

void DockTitleBar::setPinned(bool pinned)
{
    if (m_pinned == pinned) return;
    m_pinned = pinned;
    if (m_pinBtn && m_pinBtn->isChecked() != pinned) {
        m_pinBtn->blockSignals(true);
        m_pinBtn->setChecked(pinned);
        m_pinBtn->blockSignals(false);
    }
    if (m_pinBtn) {
        m_pinBtn->setIcon(ScopeIcons::glyph(
            pinned ? ScopeIcons::Glyph::Pinned : ScopeIcons::Glyph::Pin,
            pinned ? QColor(0x38, 0xBD, 0xF8) : QColor(0x8F, 0xA6, 0xBF), 13));
        m_pinBtn->setToolTip(pinned ? QStringLiteral("已固定位置（点击解锁拖动）")
                                    : QStringLiteral("固定窗口位置（禁止拖动）"));
    }
    updateDragCue();
    if (m_dock) {
        QDockWidget::DockWidgetFeatures feats = m_dock->features();
        if (pinned) feats &= ~QDockWidget::DockWidgetMovable;
        else feats |= QDockWidget::DockWidgetMovable;
        m_dock->setFeatures(feats);
    }
    emit pinnedChanged(pinned);
}

void DockTitleBar::updateDragCue()
{
    setCursor(m_pinned ? Qt::ArrowCursor : Qt::OpenHandCursor);
    m_gripLabel->setEnabled(!m_pinned);
    QPixmap grip(28, 32);
    grip.setDevicePixelRatio(2);
    grip.fill(Qt::transparent);
    QPainter painter(&grip);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(m_pinned ? QColor("#526274") : QColor("#8499AF"));
    for (int y : {4, 8, 12}) {
        painter.drawEllipse(QPointF(5, y), 1.1, 1.1);
        painter.drawEllipse(QPointF(9, y), 1.1, 1.1);
    }
    painter.end();
    m_gripLabel->setPixmap(grip);
    if (m_pinned)
        setToolTip(QStringLiteral("面板位置已固定"));
    else if (m_verticalRibbon)
        setToolTip(QStringLiteral("拖动顶部操控栏可弹出为独立浮窗或停靠到底部，双击切换浮窗"));
    else
        setToolTip(QStringLiteral("拖动标题栏移动面板，双击切换浮窗"));
}

void DockTitleBar::updateFloatingVisual(bool floating)
{
    if (m_floatBtn) {
        m_floatBtn->setIcon(ScopeIcons::glyph(
            floating ? ScopeIcons::Glyph::DockBack : ScopeIcons::Glyph::FloatWindow,
            QColor(0x8F, 0xA6, 0xBF), 13));
        m_floatBtn->setToolTip(floating ? QStringLiteral("停靠回主窗")
                                        : QStringLiteral("独立浮窗（支持拖至副屏）"));
    }
}

void DockTitleBar::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_dock && !m_pinned) {
        m_dock->setFloating(!m_dock->isFloating());
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}
