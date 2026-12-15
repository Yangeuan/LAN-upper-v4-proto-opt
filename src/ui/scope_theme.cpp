#include "scope_theme.h"

#include <QAbstractSpinBox>
#include <QApplication>
#include <QColor>
#include <QFont>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPolygonF>
#include <QProxyStyle>
#include <QStyleFactory>
#include <QStyleOption>

namespace {

class IndustrialScopeStyle final : public QProxyStyle
{
public:
    explicit IndustrialScopeStyle(QStyle *base) : QProxyStyle(base) {}

    void drawPrimitive(PrimitiveElement element, const QStyleOption *opt,
                       QPainter *p, const QWidget *widget = nullptr) const override
    {
        if (!opt || !p) {
            QProxyStyle::drawPrimitive(element, opt, p, widget);
            return;
        }
        if (element == PE_IndicatorSpinUp || element == PE_IndicatorSpinDown ||
            element == PE_IndicatorArrowUp || element == PE_IndicatorArrowDown) {
            const bool up = (element == PE_IndicatorSpinUp || element == PE_IndicatorArrowUp);
            bool editableSpin = true;
            if (const auto *spin = qobject_cast<const QAbstractSpinBox *>(widget))
                editableSpin = !spin->isReadOnly();
            const bool active = (opt->state & State_Enabled) && editableSpin;
            const bool hot = (opt->state & (State_MouseOver | State_Sunken));
            const QColor col = !active ? QColor(0x4E, 0x5E, 0x72)
                : (hot ? QColor(0xFF, 0xFF, 0xFF) : QColor(0xB8, 0xCE, 0xE6));

            p->save();
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(Qt::NoPen);
            p->setBrush(col);
            const QRect &r = opt->rect;
            const qreal cx = r.left() + r.width() * 0.5;
            const qreal cy = r.top() + r.height() * 0.5;
            const qreal halfW = qBound(2.5, r.width() * 0.28, 3.8);
            const qreal halfH = qBound(1.6, r.height() * 0.24, 2.5);
            QPolygonF tri;
            if (up) {
                tri << QPointF(cx, cy - halfH)
                    << QPointF(cx - halfW, cy + halfH)
                    << QPointF(cx + halfW, cy + halfH);
            } else {
                tri << QPointF(cx - halfW, cy - halfH)
                    << QPointF(cx + halfW, cy - halfH)
                    << QPointF(cx, cy + halfH);
            }
            p->drawPolygon(tri);
            p->restore();
            return;
        }
        if (element == PE_IndicatorCheckBox || element == PE_IndicatorViewItemCheck) {
            const bool enabled = (opt->state & State_Enabled);
            const bool checked = (opt->state & State_On);
            const bool partial = (opt->state & State_NoChange);
            const bool hover = enabled && (opt->state & State_MouseOver);

            p->save();
            p->setRenderHint(QPainter::Antialiasing, true);
            QRectF box = QRectF(opt->rect).adjusted(0.5, 0.5, -0.5, -0.5);
            const qreal side = qMin(box.width(), box.height());
            const qreal boxSide = qMin(14.0, side);
            box = QRectF(box.center().x() - boxSide * 0.5,
                         box.center().y() - boxSide * 0.5,
                         boxSide, boxSide);

            const QColor fillCol = !enabled
                ? QColor(0x0E, 0x15, 0x20)
                : (checked ? QColor(0x16, 0x4E, 0x63) : QColor(0x06, 0x0A, 0x11));
            const QColor borderCol = !enabled
                ? QColor(0x1F, 0x2E, 0x40)
                : ((hover || checked) ? QColor(0x38, 0xBD, 0xF8) : QColor(0x38, 0x4E, 0x68));
            p->setPen(QPen(borderCol, 1.0));
            p->setBrush(fillCol);
            p->drawRoundedRect(box, 3.0, 3.0);

            if (checked) {
                QPen checkPen(enabled ? QColor(0xF0, 0xF9, 0xFF) : QColor(0x64, 0x74, 0x8B),
                              1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
                p->setPen(checkPen);
                p->setBrush(Qt::NoBrush);
                QPainterPath path;
                path.moveTo(box.left() + box.width() * 0.22, box.top() + box.height() * 0.54);
                path.lineTo(box.left() + box.width() * 0.43, box.top() + box.height() * 0.75);
                path.lineTo(box.left() + box.width() * 0.80, box.top() + box.height() * 0.26);
                p->drawPath(path);
            } else if (partial) {
                p->setPen(Qt::NoPen);
                p->setBrush(enabled ? QColor(0x38, 0xBD, 0xF8) : QColor(0x4E, 0x5E, 0x72));
                p->drawRoundedRect(QRectF(box.left() + 3.0, box.center().y() - 1.0, box.width() - 6.0, 2.0), 1.0, 1.0);
            }
            p->restore();
            return;
        }
        QProxyStyle::drawPrimitive(element, opt, p, widget);
    }
};

} // namespace

namespace ScopeTheme {

void applyIndustrialTheme(QApplication &app)
{
    QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps, true);
    app.setStyle(new IndustrialScopeStyle(QStyleFactory::create(QStringLiteral("Fusion"))));

    QFont uiFont(QStringLiteral("Microsoft YaHei UI"));
    uiFont.setPixelSize(12);
    app.setFont(uiFont);

    QPalette pal;
    pal.setColor(QPalette::Window, QColor(0x06, 0x0A, 0x11));
    pal.setColor(QPalette::WindowText, QColor(0xDC, 0xE7, 0xF3));
    pal.setColor(QPalette::Base, QColor(0x0B, 0x12, 0x1C));
    pal.setColor(QPalette::AlternateBase, QColor(0x0E, 0x17, 0x24));
    pal.setColor(QPalette::ToolTipBase, QColor(0x10, 0x19, 0x26));
    pal.setColor(QPalette::ToolTipText, QColor(0xEA, 0xF6, 0xFC));
    pal.setColor(QPalette::Text, QColor(0xDC, 0xE7, 0xF3));
    pal.setColor(QPalette::Button, QColor(0x10, 0x19, 0x26));
    pal.setColor(QPalette::ButtonText, QColor(0xDC, 0xE7, 0xF3));
    pal.setColor(QPalette::Highlight, QColor(0x16, 0x4E, 0x63));
    pal.setColor(QPalette::HighlightedText, QColor(0xF8, 0xFA, 0xFC));
    pal.setColor(QPalette::Light, QColor(0x2C, 0x40, 0x58));
    pal.setColor(QPalette::Dark, QColor(0x04, 0x07, 0x0D));
    pal.setColor(QPalette::Mid, QColor(0x1F, 0x2E, 0x40));
    pal.setColor(QPalette::Disabled, QPalette::WindowText, QColor(0x5B, 0x6F, 0x86));
    pal.setColor(QPalette::Disabled, QPalette::Text, QColor(0x5B, 0x6F, 0x86));
    pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(0x4E, 0x5E, 0x72));
    app.setPalette(pal);

    static const char *kIndustrialQss = R"(
        /* ===== 全局基础层 ===== */
        QMainWindow { background-color: #060A11; }
        QMainWindow::separator { width: 4px; height: 4px; background: #142030; border: none; }
        QMainWindow::separator:hover { background: #2D5173; }
        QSplitter { qproperty-handleWidth: 4; }
        QSplitter::handle { background: #142030; border: none; }
        QSplitter::handle:hover, QSplitter::handle:pressed { background: #2D5173; }

        QWidget {
            color: #DCE7F3;
            font-family: "Microsoft YaHei UI", "Microsoft YaHei", "Segoe UI";
            font-size: 12px;
        }
        QToolTip {
            background-color: #101926;
            color: #EAF6FC;
            border: 1px solid #2C4058;
            border-radius: 4px;
            padding: 5px 8px;
        }

        /* ===== 停靠窗与标题栏 ===== */
        QDockWidget {
            background-color: #0B121C;
            border: 1px solid #1F2E40;
            color: #DCE7F3;
        }
        DockTitleBar#dockTitleBar {
            background: #0D1622;
            border-bottom: 1px solid #1F2E40;
        }
        DockTitleBar#dockTitleBar:hover {
            background: #111D2C;
        }
        DockTitleBar QToolButton {
            background: transparent;
            color: #8FA6BF;
            border: 1px solid transparent;
            border-radius: 4px;
            padding: 0;
        }
        DockTitleBar QToolButton:hover {
            background: #1B2B3F;
            border-color: #2C4058;
            color: #FFFFFF;
        }
        DockTitleBar QToolButton#dockPinBtn:checked {
            background: #133144;
            border-color: #2C5E7B;
        }
        DockTitleBar QToolButton#dockCloseBtn:hover {
            background: #47202A;
            border-color: #8A3A4C;
        }

        /* ===== 页签（顶部与底部停靠页签统一风格） ===== */
        QTabBar {
            background: #09101A;
            qproperty-drawBase: 0;
        }
        QTabBar::tab {
            background: transparent;
            color: #8FA6BF;
            padding: 6px 13px;
            border: none;
            border-bottom: 2px solid transparent;
            margin-right: 2px;
        }
        QTabBar::tab:selected {
            background: #0F1A29;
            color: #F8FAFC;
            font-weight: 600;
            border-bottom: 2px solid #38BDF8;
        }
        QTabBar::tab:hover:!selected {
            background: #111C2A;
            color: #DCE7F3;
        }

        /* ===== 菜单与工具栏 ===== */
        QMenuBar {
            background: transparent;
            border: none;
            padding: 0;
            spacing: 2px;
        }
        QMenuBar::item {
            padding: 4px 8px;
            border-radius: 4px;
            color: #9BB2C8;
            background: transparent;
        }
        QMenuBar::item:selected, QMenuBar::item:pressed {
            background-color: #16222F;
            color: #FFFFFF;
        }
        QMenu {
            background-color: #0E1723;
            border: 1px solid #2A3F57;
            border-radius: 6px;
            padding: 5px;
        }
        QMenu::item {
            padding: 6px 24px 6px 12px;
            border-radius: 5px;
            color: #E2ECF7;
        }
        QMenu::item:checked {
            background-color: #12384D;
            color: #7DD3FC;
            font-weight: 600;
        }
        QMenu::item:selected {
            background-color: #164E63;
            color: #FFFFFF;
        }
        QMenu::separator {
            height: 1px;
            background: #1C2B3D;
            margin: 4px 8px;
        }

        QToolBar {
            background-color: #09101A;
            border-bottom: 1px solid #1F2E40;
            spacing: 6px;
            padding: 3px 8px;
        }
        QToolBar::separator {
            width: 1px;
            background: #1F2E40;
            margin: 5px 4px;
        }

        /* ===== 通用按钮 / 输入 / 语义角色 ===== */
        QPushButton {
            background-color: #0F1825;
            color: #DCE7F3;
            border: 1px solid #273B52;
            border-radius: 5px;
            padding: 4px 10px;
            min-height: 20px;
        }
        QPushButton:hover:enabled {
            background-color: #16222F;
            border-color: #38BDF8;
            color: #FFFFFF;
        }
        QPushButton:pressed:enabled {
            background-color: #13394D;
        }
        QPushButton:checked {
            background-color: #164E63;
            border-color: #38BDF8;
            color: #FFFFFF;
            font-weight: 600;
        }
        QPushButton:disabled {
            background-color: #0B111A;
            border-color: #1B2736;
            color: #526478;
        }
        QPushButton[btnRole="primary"] {
            background-color: #164E63;
            border-color: #38BDF8;
            color: #FFFFFF;
            font-weight: 600;
        }
        QPushButton[btnRole="primary"]:hover:enabled {
            background-color: #1C627C;
            border-color: #7DD3FC;
        }
        QPushButton[btnRole="danger"]:hover:enabled {
            background-color: #471E28;
            border-color: #F87171;
            color: #FFE4E6;
        }
        QPushButton[btnRole="chip"] {
            background-color: #0B121C;
            border: 1px solid #26394E;
            border-radius: 10px;
            padding: 2px 9px;
            min-height: 18px;
            color: #8FA6BF;
            font-size: 11px;
        }
        QPushButton[btnRole="chip"]:hover:enabled {
            border-color: #38BDF8;
            color: #DCE7F3;
        }
        QPushButton[btnRole="chip"]:checked {
            background-color: #133F56;
            border-color: #38BDF8;
            color: #FFFFFF;
            font-weight: 600;
        }

        QToolButton {
            color: #C4D3E3;
            background: transparent;
            border: 1px solid transparent;
            padding: 4px 7px;
            border-radius: 4px;
        }
        QToolButton:hover:enabled {
            background-color: #16222F;
            border-color: #2C4058;
            color: #FFFFFF;
        }
        QToolButton:checked {
            background-color: #164E63;
            border-color: #38BDF8;
            color: #FFFFFF;
            font-weight: 600;
        }
        QToolButton:disabled {
            color: #526478;
            border-color: transparent;
            background: transparent;
        }

        QLineEdit {
            background-color: #060A11;
            color: #DCE7F3;
            border: 1px solid #2C4058;
            border-radius: 4px;
            padding: 3px 8px;
            min-height: 20px;
            selection-background-color: #164E63;
        }
        QLineEdit:hover:enabled { border-color: #3D5B7A; }
        QLineEdit:focus { border-color: #38BDF8; }
        QLineEdit:disabled { background-color: #0B111A; border-color: #1B2736; color: #526478; }

        /* ===== 状态栏 ===== */
        QStatusBar {
            background-color: #09101A;
            border-top: 1px solid #1F2E40;
            color: #8FA6BF;
            font-size: 11px;
            min-height: 26px;
        }
        QStatusBar::item { border: none; }

        /* ===== 树 / 列表 / 表格 ===== */
        QTreeWidget, QListView, QListWidget {
            background-color: #0B121C;
            border: 1px solid #1F2E40;
            border-radius: 4px;
            alternate-background-color: #0E1622;
            outline: 0;
        }
        QTreeWidget::item { height: 24px; padding: 1px 2px; }
        QTreeWidget::item:hover, QListWidget::item:hover { background-color: #152233; }
        QTreeWidget::item:selected, QListWidget::item:selected { background-color: #164E63; color: #FFFFFF; }

        QTableWidget, QTableView {
            background-color: #0A1019;
            border: 1px solid #1C2B3D;
            border-radius: 5px;
            alternate-background-color: #0D1521;
            gridline-color: #142030;
            selection-background-color: #164E63;
            selection-color: #FFFFFF;
            outline: 0;
        }
        QHeaderView::section {
            background-color: #0D1623;
            color: #96ADC6;
            border: none;
            border-right: 1px solid #192738;
            border-bottom: 1px solid #1E2E42;
            padding: 5px 8px;
            font-size: 11px;
            font-weight: 600;
        }

        /* ===== 下拉框与数值框 ===== */
        QComboBox {
            background-color: #060B12;
            border: 1px solid #273B52;
            border-radius: 5px;
            padding: 2px 8px;
            color: #E2ECF7;
            min-height: 22px;
        }
        QComboBox:hover:enabled { border-color: #38BDF8; }
        QComboBox:disabled { color: #526478; border-color: #1B2736; background-color: #0B111A; }
        QComboBox::drop-down {
            subcontrol-origin: border;
            subcontrol-position: top right;
            width: 20px;
            background-color: #121D2B;
            border-left: 1px solid #26394E;
            border-top-right-radius: 4px;
            border-bottom-right-radius: 4px;
        }
        QComboBox::drop-down:hover:enabled { background-color: #1A2C40; border-left-color: #38BDF8; }
        QComboBox::drop-down:disabled { background-color: #0C121B; border-color: #1B2736; }
        QComboBox::down-arrow { image: url(:/ui/arrow_down.png); width: 9px; height: 6px; }
        QComboBox::down-arrow:disabled { image: url(:/ui/arrow_down_dim.png); }
        QComboBox QAbstractItemView {
            background-color: #0F1824;
            color: #DCE7F3;
            border: 1px solid #2C4058;
            selection-background-color: #164E63;
            selection-color: #FFFFFF;
            outline: 0;
        }

        QDoubleSpinBox, QSpinBox {
            background-color: #060A11;
            border: 1px solid #2C4058;
            border-radius: 4px;
            padding: 2px 6px;
            color: #DCE7F3;
            font-family: "Consolas", "Cascadia Mono", monospace;
            min-height: 22px;
        }
        QDoubleSpinBox:hover:enabled, QSpinBox:hover:enabled { border-color: #3D5B7A; }
        QDoubleSpinBox:focus, QSpinBox:focus { border-color: #38BDF8; }
        QDoubleSpinBox:disabled, QSpinBox:disabled,
        QDoubleSpinBox[readOnly="true"], QSpinBox[readOnly="true"] {
            background-color: #0B111A;
            border-color: #1B2736;
            color: #5B6F86;
        }
        QDoubleSpinBox::up-button, QSpinBox::up-button {
            subcontrol-origin: border;
            subcontrol-position: top right;
            width: 18px;
            background-color: #121D2B;
            border-left: 1px solid #26394E;
            border-top-right-radius: 4px;
        }
        QDoubleSpinBox::down-button, QSpinBox::down-button {
            subcontrol-origin: border;
            subcontrol-position: bottom right;
            width: 18px;
            background-color: #121D2B;
            border-left: 1px solid #26394E;
            border-bottom-right-radius: 4px;
        }
        QDoubleSpinBox::up-arrow, QSpinBox::up-arrow { image: url(:/ui/arrow_up.png); width: 8px; height: 5px; }
        QDoubleSpinBox::up-arrow:disabled, QSpinBox::up-arrow:disabled,
        QDoubleSpinBox[readOnly="true"]::up-arrow, QSpinBox[readOnly="true"]::up-arrow { image: url(:/ui/arrow_up_dim.png); }
        QDoubleSpinBox::down-arrow, QSpinBox::down-arrow { image: url(:/ui/arrow_down.png); width: 8px; height: 5px; }
        QDoubleSpinBox::down-arrow:disabled, QSpinBox::down-arrow:disabled,
        QDoubleSpinBox[readOnly="true"]::down-arrow, QSpinBox[readOnly="true"]::down-arrow { image: url(:/ui/arrow_down_dim.png); }
        QDoubleSpinBox::up-button:hover:enabled, QSpinBox::up-button:hover:enabled,
        QDoubleSpinBox::down-button:hover:enabled, QSpinBox::down-button:hover:enabled {
            background-color: #1A2C40;
            border-left-color: #38BDF8;
        }
        QDoubleSpinBox::up-button:pressed, QSpinBox::up-button:pressed,
        QDoubleSpinBox::down-button:pressed, QSpinBox::down-button:pressed {
            background-color: #164E63;
        }
        QDoubleSpinBox::up-button:disabled, QSpinBox::up-button:disabled,
        QDoubleSpinBox::down-button:disabled, QSpinBox::down-button:disabled,
        QDoubleSpinBox[readOnly="true"]::up-button, QSpinBox[readOnly="true"]::up-button,
        QDoubleSpinBox[readOnly="true"]::down-button, QSpinBox[readOnly="true"]::down-button {
            background-color: #0C121B;
            border-color: #1B2736;
        }
        QDoubleSpinBox#triggerLevel::up-button, QDoubleSpinBox#triggerLevel::down-button,
        QDoubleSpinBox#cursorTime1::up-button, QDoubleSpinBox#cursorTime1::down-button,
        QDoubleSpinBox#cursorTime2::up-button, QDoubleSpinBox#cursorTime2::down-button,
        QDoubleSpinBox#cursorVoltage1::up-button, QDoubleSpinBox#cursorVoltage1::down-button,
        QDoubleSpinBox#cursorVoltage2::up-button, QDoubleSpinBox#cursorVoltage2::down-button {
            width: 0px; border: none; background: transparent;
        }
        QDoubleSpinBox#triggerLevel::up-arrow, QDoubleSpinBox#triggerLevel::down-arrow,
        QDoubleSpinBox#cursorTime1::up-arrow, QDoubleSpinBox#cursorTime1::down-arrow,
        QDoubleSpinBox#cursorTime2::up-arrow, QDoubleSpinBox#cursorTime2::down-arrow,
        QDoubleSpinBox#cursorVoltage1::up-arrow, QDoubleSpinBox#cursorVoltage1::down-arrow,
        QDoubleSpinBox#cursorVoltage2::up-arrow, QDoubleSpinBox#cursorVoltage2::down-arrow {
            image: none; width: 0px; height: 0px;
        }

        /* ===== 复选框 / 分组卡片 / 进度条 / 滚动条 ===== */
        QCheckBox { spacing: 6px; color: #DCE7F3; }
        QCheckBox:disabled { color: #526478; }

        QGroupBox {
            border: 1px solid #1F2E40;
            border-radius: 6px;
            margin-top: 10px;
            padding: 8px 6px 6px 6px;
            background-color: #0E1622;
        }
        QGroupBox::title {
            subcontrol-origin: margin;
            subcontrol-position: top left;
            left: 10px;
            padding: 0 5px;
            color: #38BDF8;
            font-weight: 600;
            background-color: #0B121C;
        }

        QProgressBar {
            background: #142030;
            border: none;
            border-radius: 3px;
            text-align: center;
            color: #EAF6FC;
            font-size: 11px;
        }
        QProgressBar::chunk {
            background: #38BDF8;
            border-radius: 3px;
        }

        QFrame#triggerFlyoutPopup {
            background-color: #0F1824;
            border: 1px solid #38BDF8;
            border-radius: 6px;
        }

        QSlider::groove:horizontal { height: 4px; background: #1A273B; border-radius: 2px; }
        QSlider::handle:horizontal { width: 10px; height: 14px; margin: -5px 0; border-radius: 3px; background: #38BDF8; border: 1px solid #7DD3FC; }

        QScrollBar:vertical { background: #070C14; width: 8px; margin: 0; }
        QScrollBar::handle:vertical { background: #263A52; border-radius: 4px; min-height: 24px; }
        QScrollBar::handle:vertical:hover { background: #3B5B7D; }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }

        QScrollBar:horizontal { background: #070C14; height: 8px; margin: 0; }
        QScrollBar::handle:horizontal { background: #263A52; border-radius: 4px; min-width: 24px; }
        QScrollBar::handle:horizontal:hover { background: #3B5B7D; }
        QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; }
        QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal { background: transparent; }

        /* ===== 顶栏与状态栏胶囊 ===== */
        QFrame#topCommandRow {
            background-color: #09101A;
            border-bottom: 1px solid #1F2E40;
        }
        QFrame#topParamRow {
            background-color: #0B121C;
            border-bottom: 1px solid #1F2E40;
        }
        QFrame#replayScreenHeader {
            background-color: #081320;
            border-bottom: 1px solid #1F2E40;
        }
        QFrame[card="true"] {
            background-color: #101926;
            border: 1px solid #1F2E40;
            border-radius: 6px;
        }
    )";
    app.setStyleSheet(QString::fromLatin1(kIndustrialQss));
}

} // namespace ScopeTheme
