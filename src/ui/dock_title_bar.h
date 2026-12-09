#ifndef DOCK_TITLE_BAR_H
#define DOCK_TITLE_BAR_H

#include <QString>
#include <QWidget>

class QBoxLayout;
class QDockWidget;
class QLabel;
class QMouseEvent;
class QToolButton;

class DockTitleBar : public QWidget
{
    Q_OBJECT
public:
    explicit DockTitleBar(QDockWidget *dock, const QString &title, QWidget *parent = nullptr);
    ~DockTitleBar() override = default;

    void setTitle(const QString &title);
    QString title() const;

    bool isPinned() const { return m_pinned; }
    void setPinned(bool pinned);

    void setVerticalRibbonMode(bool vertical);
    bool isVerticalRibbonMode() const { return m_verticalRibbon; }

    QToolButton *pinButton() const { return m_pinBtn; }
    QToolButton *floatButton() const { return m_floatBtn; }
    QToolButton *closeButton() const { return m_closeBtn; }

signals:
    void pinnedChanged(bool pinned);

protected:
    void mouseDoubleClickEvent(QMouseEvent *event) override;

private:
    void updateFloatingVisual(bool floating);
    void updateDragCue();

    QDockWidget *m_dock = nullptr;
    QBoxLayout *m_layout = nullptr;
    QLabel *m_titleLabel = nullptr;
    QLabel *m_gripLabel = nullptr;
    QToolButton *m_pinBtn = nullptr;
    QToolButton *m_floatBtn = nullptr;
    QToolButton *m_closeBtn = nullptr;
    bool m_pinned = false;
    bool m_verticalRibbon = false;
};

#endif // DOCK_TITLE_BAR_H
