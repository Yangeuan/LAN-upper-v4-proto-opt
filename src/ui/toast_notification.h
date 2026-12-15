#ifndef TOAST_NOTIFICATION_H
#define TOAST_NOTIFICATION_H

#include <QFrame>
#include <QList>
#include <QPointer>
#include <QString>
#include <QTimer>

class QLabel;
class QPropertyAnimation;

class ScopeToast : public QFrame
{
    Q_OBJECT
public:
    enum class Level {
        Info = 0,
        Success,
        Warning,
        Error
    };

    static void showToast(QWidget *hostWindow,
                          const QString &message,
                          Level level = Level::Info,
                          int durationMs = 3200);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    explicit ScopeToast(QWidget *hostWindow, const QString &message, Level level, int durationMs);
    static void repositionAll(QWidget *hostWindow);

    Level m_level = Level::Info;
    QLabel *m_label = nullptr;
    QTimer m_timer;
};

#endif // TOAST_NOTIFICATION_H
