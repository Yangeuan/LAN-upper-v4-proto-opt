#include "toast_notification.h"

#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QPainter>
#include <QPropertyAnimation>

namespace {

QList<QPointer<ScopeToast>> g_activeToasts;

QColor accentForLevel(ScopeToast::Level lv)
{
    switch (lv) {
    case ScopeToast::Level::Success: return QColor(0x10, 0xB9, 0x81);
    case ScopeToast::Level::Warning: return QColor(0xF5, 0x9E, 0x0B);
    case ScopeToast::Level::Error:   return QColor(0xEF, 0x44, 0x44);
    case ScopeToast::Level::Info:
    default:                         return QColor(0x38, 0xBD, 0xF8);
    }
}

QString badgeForLevel(ScopeToast::Level lv)
{
    switch (lv) {
    case ScopeToast::Level::Success: return QStringLiteral("✓");
    case ScopeToast::Level::Warning: return QStringLiteral("!");
    case ScopeToast::Level::Error:   return QStringLiteral("✕");
    case ScopeToast::Level::Info:
    default:                         return QStringLiteral("i");
    }
}

} // namespace

ScopeToast::ScopeToast(QWidget *hostWindow, const QString &message, Level level, int durationMs)
    : QFrame(hostWindow)
    , m_level(level)
{
    setObjectName(QStringLiteral("scopeToastBanner"));
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_DeleteOnClose, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);

    auto *lay = new QHBoxLayout(this);
    lay->setContentsMargins(14, 8, 14, 8);
    lay->setSpacing(9);

    const QColor acc = accentForLevel(level);
    auto *iconLbl = new QLabel(badgeForLevel(level), this);
    iconLbl->setFixedSize(18, 18);
    iconLbl->setAlignment(Qt::AlignCenter);
    iconLbl->setStyleSheet(QStringLiteral(
        "color:#060A11; background:%1; border-radius:9px; font-weight:800; font-size:11px;")
        .arg(acc.name()));
    lay->addWidget(iconLbl, 0, Qt::AlignVCenter);

    m_label = new QLabel(message, this);
    m_label->setWordWrap(true);
    m_label->setMaximumWidth(420);
    m_label->setStyleSheet(QStringLiteral(
        "color:#F1F5F9; font-size:12px; font-weight:500; background:transparent;"));
    lay->addWidget(m_label, 1, Qt::AlignVCenter);

    adjustSize();

    auto *eff = new QGraphicsOpacityEffect(this);
    eff->setOpacity(0.96);
    setGraphicsEffect(eff);

    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this, eff, hostWindow]() {
        auto *fade = new QPropertyAnimation(eff, "opacity", this);
        fade->setDuration(220);
        fade->setStartValue(0.96);
        fade->setEndValue(0.0);
        connect(fade, &QPropertyAnimation::finished, this, [this, hostWindow]() {
            g_activeToasts.removeAll(this);
            close();
            repositionAll(hostWindow);
        });
        fade->start(QAbstractAnimation::DeleteWhenStopped);
    });
    m_timer.start(qBound(1200, durationMs, 10000));
}

void ScopeToast::showToast(QWidget *hostWindow, const QString &message, Level level, int durationMs)
{
    if (!hostWindow || !hostWindow->isVisible() || message.trimmed().isEmpty())
        return;

    for (int i = g_activeToasts.size() - 1; i >= 0; --i) {
        if (!g_activeToasts.at(i) || g_activeToasts.at(i)->parentWidget() != hostWindow)
            g_activeToasts.removeAt(i);
    }
    while (g_activeToasts.size() >= 3) {
        if (ScopeToast *oldest = g_activeToasts.takeFirst())
            oldest->close();
    }

    auto *toast = new ScopeToast(hostWindow, message, level, durationMs);
    g_activeToasts.append(toast);
    toast->show();
    toast->raise();
    repositionAll(hostWindow);
}

void ScopeToast::repositionAll(QWidget *hostWindow)
{
    if (!hostWindow) return;
    int anchorRight = hostWindow->width() - 18;
    int y = 122;
    if (auto *mw = qobject_cast<QMainWindow *>(hostWindow)) {
        if (QWidget *cw = mw->centralWidget()) {
            if (cw->isVisible() && cw->width() > 240) {
                const QPoint cwTopLeft = cw->mapTo(hostWindow, QPoint(0, 0));
                anchorRight = cwTopLeft.x() + cw->width() - 16;
                y = cwTopLeft.y() + 42; // Safely below top command bars AND waveform top HUD pills
            }
        }
    }
    for (const auto &ptr : g_activeToasts) {
        if (!ptr || ptr->parentWidget() != hostWindow) continue;
        ptr->adjustSize();
        const int x = qMax(12, anchorRight - ptr->width());
        ptr->move(x, y);
        ptr->raise();
        y += ptr->height() + 8;
    }
}

void ScopeToast::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    const QColor acc = accentForLevel(m_level);

    p.setPen(QPen(QColor(acc.red(), acc.green(), acc.blue(), 145), 1.0));
    p.setBrush(QColor(0x0D, 0x16, 0x24, 244));
    p.drawRoundedRect(r, 6.0, 6.0);

    p.setPen(Qt::NoPen);
    p.setBrush(acc);
    p.drawRoundedRect(QRectF(r.left() + 1.0, r.top() + 5.0, 3.2, r.height() - 10.0), 1.5, 1.5);
}
