#include "MainWindow.h"

#include "channel_inspector.h"
#include "device_storage_controller.h"
#include "dock_title_bar.h"
#include "fft_panel.h"
#include "eye_diagram_dock.h"
#include "measure_panel.h"
#include "parameterpanel.h"
#include "plotarea.h"
#include "protocol_decode_controller.h"
#include "protocol_dock_widget.h"
#include "protocol_error_monitor.h"
#include "protocol_panel.h"
#include "record_replay_dialog.h"
#include "replay_timeline_bar.h"
#include "scope_icons.h"
#include "scope_quick_bar.h"
#include "channel_quick_popup.h"
#include "si_unit_input.h"
#include "tdms_reader.h"
#include "toast_notification.h"
#include "waveformwidget.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFocusEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWidgetAction>
#include <cmath>

namespace {

class PowerQualitySummary final : public QWidget
{
public:
    explicit PowerQualitySummary(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("powerQualitySummary"));
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);

        auto *card = new QFrame(this);
        card->setObjectName(QStringLiteral("powerQualityCard"));
        card->setStyleSheet(QStringLiteral(
            "QFrame#powerQualityCard {"
            "  background:#0B1019; border:1px solid #304055; border-radius:2px;"
            "}"));
        auto *cardLay = new QVBoxLayout(card);
        cardLay->setContentsMargins(0, 0, 0, 0);
        cardLay->setSpacing(0);

        // 顶部通道与样窗状态带
        auto *header = new QFrame(card);
        header->setObjectName(QStringLiteral("powerQualityHeader"));
        header->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        header->setStyleSheet(QStringLiteral(
            "QFrame#powerQualityHeader {"
            "  background:#121B28; border:none; border-bottom:1px solid #24354A;"
            "}"));
        auto *headerLay = new QHBoxLayout(header);
        headerLay->setContentsMargins(8, 5, 8, 5);
        headerLay->setSpacing(6);

        m_channelBadge = new QLabel(header);
        m_channelBadge->setObjectName(QStringLiteral("powerQualityChannelBadge"));
        m_channelBadge->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        m_channelBadge->setTextFormat(Qt::PlainText);
        headerLay->addWidget(m_channelBadge, 0, Qt::AlignVCenter);

        m_source = new QLabel(header);
        m_source->setObjectName(QStringLiteral("powerQualityWindowMeta"));
        m_source->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        m_source->setTextFormat(Qt::PlainText);
        m_source->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        m_source->setStyleSheet(QStringLiteral(
            "color:#8FA9C0; font-family:\"Consolas\", monospace; font-size:11px; background:transparent;"));
        headerLay->addWidget(m_source, 1, Qt::AlignVCenter);
        cardLay->addWidget(header, 0);

        // 主体指标卡片网格 + 底部极值/纹波状态条
        auto *body = new QWidget(card);
        body->setStyleSheet(QStringLiteral("background:transparent;"));
        auto *bodyLay = new QVBoxLayout(body);
        bodyLay->setContentsMargins(6, 6, 6, 6);
        bodyLay->setSpacing(6);

        m_grid = new QGridLayout;
        m_grid->setContentsMargins(0, 0, 0, 0);
        m_grid->setHorizontalSpacing(5);
        m_grid->setVerticalSpacing(5);

        struct MetricSpec {
            QString name;
            const char *symbol;
            const char *accent;
            const char *valueColor;
            const char *tooltip;
        };
        const MetricSpec specs[MetricCount] = {
            {ScopeDsp::metricName(MeasureMetric::Rms),   "RMS",  "#38D6F5", "#EAF6FC", "总有效值（含直流与交流分量）"},
            {ScopeDsp::metricName(MeasureMetric::Mean),  "DC",   "#38D6F5", "#D6EBF8", "直流分量 / 算术平均值"},
            {ScopeDsp::metricName(MeasureMetric::AcRms), "AC",   "#F0B44C", "#FFE09E", "去直流后的交流有效值（纹波有效值）"},
            {ScopeDsp::metricName(MeasureMetric::Vpp),   "Vpp",  "#38D6F5", "#7FE0FF", "最大值与最小值之差（Vmax − Vmin）"},
            {ScopeDsp::metricName(MeasureMetric::Freq),  "FREQ", "#38D9A9", "#8CF0CE", "当前采样窗口内测得的主信号频率"},
            {QStringLiteral("峰值因数"),                  "CF",   "#F0B44C", "#F4CA7A", "波峰因数 max(|Vmin|, |Vmax|) / Vrms（纯正弦波为 1.414）"}
        };

        for (int i = 0; i < MetricCount; ++i) {
            m_activeValueColors[i] = QString::fromLatin1(specs[i].valueColor);

            auto *tile = new QFrame(body);
            tile->setObjectName(QStringLiteral("powerQualityTile%1").arg(i));
            tile->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            tile->setMinimumHeight(46);
            tile->setToolTip(QString::fromUtf8(specs[i].tooltip));
            tile->setStyleSheet(QStringLiteral(
                "QFrame#powerQualityTile%1 {"
                "  background:#111926; border:1px solid #26384E;"
                "  border-left:3px solid %2; border-radius:2px;"
                "}").arg(i).arg(QString::fromLatin1(specs[i].accent)));

            auto *tileLay = new QVBoxLayout(tile);
            tileLay->setContentsMargins(7, 4, 7, 5);
            tileLay->setSpacing(2);

            auto *topRow = new QHBoxLayout;
            topRow->setContentsMargins(0, 0, 0, 0);
            topRow->setSpacing(4);

            auto *nameLbl = new QLabel(specs[i].name, tile);
            nameLbl->setTextFormat(Qt::PlainText);
            nameLbl->setStyleSheet(QStringLiteral(
                "color:#93ABC2; font-size:11px; background:transparent;"));
            topRow->addWidget(nameLbl);
            topRow->addStretch(1);

            auto *symLbl = new QLabel(QString::fromLatin1(specs[i].symbol), tile);
            symLbl->setTextFormat(Qt::PlainText);
            symLbl->setStyleSheet(QStringLiteral(
                "color:%1; background:#0C1420; border:1px solid #223347; border-radius:2px;"
                " padding:0px 4px; font-family:\"Consolas\", monospace; font-size:9px; font-weight:bold;")
                .arg(QString::fromLatin1(specs[i].accent)));
            topRow->addWidget(symLbl);
            tileLay->addLayout(topRow);

            m_values[i] = new QLabel(tile);
            m_values[i]->setTextFormat(Qt::PlainText);
            m_values[i]->setObjectName(QStringLiteral("powerQualityValue%1").arg(i));
            tileLay->addWidget(m_values[i]);

            m_tiles[i] = tile;
        }
        relayoutGrid(2);
        bodyLay->addLayout(m_grid);

        m_footer = new QFrame(body);
        m_footer->setObjectName(QStringLiteral("powerQualityFooter"));
        m_footer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        auto *footerLay = new QVBoxLayout(m_footer);
        footerLay->setContentsMargins(8, 5, 8, 5);
        footerLay->setSpacing(0);

        m_note = new QLabel(m_footer);
        m_note->setTextFormat(Qt::PlainText);
        m_note->setObjectName(QStringLiteral("powerQualityNote"));
        m_note->setWordWrap(true);
        footerLay->addWidget(m_note);
        bodyLay->addWidget(m_footer);

        cardLay->addWidget(body, 0);
        outer->addWidget(card, 0);
        outer->addStretch(1);

        setReading({}, {}, {}, 0.0);
    }

    void setReading(const ScopeMeasureResult &r, const QString &source,
                    const QString &unit, double rate, const QColor &traceColor = QColor())
    {
        const QString dash = QStringLiteral("—");
        const QString accentHex = traceColor.isValid() ? traceColor.name() : QStringLiteral("#38D6F5");
        const QString chText = source.isEmpty() ? QStringLiteral("待机") : source;
        if (m_channelBadge->text() != chText)
            m_channelBadge->setText(chText);
        if (m_lastBadgeAccent != accentHex) {
            m_lastBadgeAccent = accentHex;
            m_channelBadge->setStyleSheet(QStringLiteral(
                "color:#EAF6FC; background:#0E1A2A; border:1px solid #2D435C;"
                " border-left:3px solid %1; border-radius:2px; padding:1px 7px 1px 6px;"
                " font-family:\"Consolas\", monospace; font-size:11px; font-weight:bold;")
                .arg(accentHex));
        }

        if (!r.valid) {
            for (int i = 0; i < MetricCount; ++i)
                setMetricValue(i, dash, false);
            if (m_source->text() != QStringLiteral("等待采样"))
                m_source->setText(QStringLiteral("等待采样"));
            applyFooterStyle(false);
            if (m_note->text() != QStringLiteral("待机 · 当前通道暂无连续样点"))
                m_note->setText(QStringLiteral("待机 · 当前通道暂无连续样点"));
            return;
        }

        QString sampleWindow = QStringLiteral("%1 点").arg(locale().toString(r.points));
        if (rate > 0.0)
            sampleWindow += QStringLiteral(" · %1").arg(ScopeDsp::formatSiValue(r.points / rate, QStringLiteral("s"), 4));
        if (m_source->text() != sampleWindow)
            m_source->setText(sampleWindow);

        auto valueText = [&](double value) { return ScopeDsp::formatSiValue(value, unit, 4); };
        setMetricValue(Rms, valueText(r.rmsV), true);
        setMetricValue(Mean, valueText(r.meanV), true);
        setMetricValue(AcRms, valueText(r.acRmsV), true);
        setMetricValue(PeakToPeak, valueText(r.vpp), true);
        if (r.freqHz > 0.0)
            setMetricValue(Frequency, ScopeDsp::formatSiValue(r.freqHz, QStringLiteral("Hz"), 4), true);
        else
            setMetricValue(Frequency, dash, false);

        QString note = QStringLiteral("最小值 %1  ·  最大值 %2").arg(valueText(r.minV), valueText(r.maxV));
        QString secondLine;
        if (r.rmsV > 1e-12) {
            const double peak = qMax(std::abs(r.minV), std::abs(r.maxV));
            setMetricValue(Crest, QString::number(peak / r.rmsV, 'g', 4), true);
            secondLine = QStringLiteral("纹波占比 (AC/RMS) %1%").arg(100.0 * r.acRmsV / r.rmsV, 0, 'g', 3);
        } else {
            setMetricValue(Crest, dash, false);
        }
        if (r.freqHz <= 0.0) {
            if (!secondLine.isEmpty()) secondLine += QStringLiteral("  ·  ");
            secondLine += QStringLiteral("未检测到稳定周期");
        }
        if (!secondLine.isEmpty())
            note += QLatin1Char('\n') + secondLine;
        applyFooterStyle(true);
        if (m_note->text() != note)
            m_note->setText(note);
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        const int cols = (width() >= 420) ? 3 : 2;
        if (cols != m_columns) relayoutGrid(cols);
    }

private:
    void relayoutGrid(int cols)
    {
        m_columns = cols;
        while (QLayoutItem *item = m_grid->takeAt(0))
            delete item;
        for (int c = 0; c < 3; ++c)
            m_grid->setColumnStretch(c, c < cols ? 1 : 0);
        for (int i = 0; i < MetricCount; ++i)
            m_grid->addWidget(m_tiles[i], i / cols, i % cols);
        m_grid->invalidate();
        updateGeometry();
    }

    void setMetricValue(int idx, const QString &text, bool active)
    {
        if (m_values[idx]->text() != text)
            m_values[idx]->setText(text);
        if (m_lastMetricActive[idx] != (active ? 1 : 0)) {
            m_lastMetricActive[idx] = active ? 1 : 0;
            m_values[idx]->setStyleSheet(QStringLiteral(
                "color:%1; font-family:\"Consolas\", monospace; font-size:13px;"
                " font-weight:bold; background:transparent;")
                .arg(active ? m_activeValueColors[idx] : QStringLiteral("#4E6278")));
        }
    }

    void applyFooterStyle(bool active)
    {
        const int want = active ? 1 : 0;
        if (m_lastFooterActive == want) return;
        m_lastFooterActive = want;
        m_footer->setStyleSheet(QStringLiteral(
            "QFrame#powerQualityFooter {"
            "  background:#0E1623; border:1px solid %1;"
            "  border-left:3px solid %2; border-radius:2px;"
            "}").arg(active ? QStringLiteral("#253951") : QStringLiteral("#1F2D40"),
                     active ? QStringLiteral("#39A5C8") : QStringLiteral("#46586D")));
        m_note->setStyleSheet(QStringLiteral(
            "color:%1; font-family:\"Consolas\", \"Microsoft YaHei\", monospace;"
            " font-size:11px; background:transparent;")
            .arg(active ? QStringLiteral("#B4CAE0") : QStringLiteral("#7F95AD")));
    }

    enum { Rms, Mean, AcRms, PeakToPeak, Frequency, Crest, MetricCount };
    QGridLayout *m_grid = nullptr;
    QFrame *m_tiles[MetricCount]{};
    QLabel *m_values[MetricCount]{};
    QString m_activeValueColors[MetricCount];
    int m_lastMetricActive[MetricCount]{-1, -1, -1, -1, -1, -1};
    int m_lastFooterActive = -1;
    QString m_lastBadgeAccent;
    QLabel *m_channelBadge = nullptr;
    QLabel *m_source = nullptr;
    QFrame *m_footer = nullptr;
    QLabel *m_note = nullptr;
    int m_columns = 0;
};

class AutoFitScrollArea final : public QScrollArea
{
public:
    explicit AutoFitScrollArea(QWidget *content, bool pinTop, QWidget *parent = nullptr)
        : QScrollArea(parent), m_content(content)
    {
        setFrameShape(QFrame::NoFrame);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        setWidgetResizable(true);
        setStyleSheet(QStringLiteral(
            "QScrollArea { background:transparent; border:none; }"
            "QScrollArea > QWidget > QWidget { background:transparent; }"));
        if (pinTop) {
            auto *wrap = new QWidget(this);
            wrap->setStyleSheet(QStringLiteral("background:transparent;"));
            auto *lay = new QVBoxLayout(wrap);
            lay->setContentsMargins(0, 0, 0, 0);
            lay->setSpacing(0);
            lay->addWidget(content, 0, Qt::AlignTop);
            lay->addStretch(1);
            setWidget(wrap);
        } else {
            setWidget(content);
        }
        if (m_content) m_content->installEventFilter(this);
    }

    QSize sizeHint() const override
    {
        if (m_content) {
            const QSize sh = m_content->sizeHint();
            return QSize(sh.width() + frameWidth() * 2, sh.height() + frameWidth() * 2);
        }
        return QScrollArea::sizeHint();
    }

    QSize minimumSizeHint() const override
    {
        return QSize(210, 72);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == m_content && event->type() == QEvent::LayoutRequest)
            updateGeometry();
        return QScrollArea::eventFilter(watched, event);
    }

private:
    QWidget *m_content = nullptr;
};

class CenteredCommandHeader final : public QWidget
{
public:
    explicit CenteredCommandHeader(QWidget *parent = nullptr) : QWidget(parent) {}

    void setZones(QWidget *left, QWidget *center, QWidget *right)
    {
        m_left = left;
        m_center = center;
        m_right = right;
        for (QWidget *w : {m_left, m_center, m_right}) {
            if (w) w->installEventFilter(this);
        }
        layoutChildren();
    }

    QSize minimumSizeHint() const override
    {
        const int lw = m_left ? m_left->minimumSizeHint().width() : 0;
        const int cw = m_center ? m_center->minimumSizeHint().width() : 0;
        const int rw = m_right ? m_right->minimumSizeHint().width() : 0;
        return QSize(16 + lw + cw + rw + 16, height() > 0 ? height() : 44);
    }

protected:
    void resizeEvent(QResizeEvent *e) override
    {
        QWidget::resizeEvent(e);
        layoutChildren();
    }

    void showEvent(QShowEvent *e) override
    {
        QWidget::showEvent(e);
        layoutChildren();
    }

    bool eventFilter(QObject *watched, QEvent *e) override
    {
        if ((watched == m_left || watched == m_center || watched == m_right)
            && (e->type() == QEvent::LayoutRequest || e->type() == QEvent::Resize)) {
            if (!m_layingOut) layoutChildren();
        }
        return QWidget::eventFilter(watched, e);
    }

    bool event(QEvent *e) override
    {
        if (e->type() == QEvent::LayoutRequest && !m_layingOut)
            layoutChildren();
        return QWidget::event(e);
    }

private:
    void layoutChildren()
    {
        if (!m_left || !m_center || !m_right || width() <= 0 || height() <= 0) return;
        m_layingOut = true;
        const int padX = 8;
        const int gap = 8;
        const int w = width();
        const int h = height();
        const QSize ls = m_left->sizeHint();
        const QSize cs = m_center->sizeHint();
        const QSize rs = m_right->sizeHint();

        const int lw = ls.width();
        const int cw = cs.width();
        const int rw = rs.width();

        // 目标：将「示波 | 存储 | 回放」严格放在整条顶栏的正中间，仅在窗口过窄时防重叠退让
        int cx = (w - cw) / 2;
        const int minCx = padX + lw + gap;
        const int maxCx = w - padX - rw - gap - cw;
        if (minCx <= maxCx) {
            cx = qBound(minCx, cx, maxCx);
        } else {
            const int avail = qMax(0, w - padX * 2 - cw - gap * 2);
            const int leftAlloc = (lw + rw > 0) ? (avail * lw) / (lw + rw) : avail / 2;
            cx = padX + leftAlloc + gap;
        }

        const int leftW = qMin(lw, qMax(0, cx - gap - padX));
        const int rightX = qMax(cx + cw + gap, w - padX - rw);
        const int rightW = qMax(0, w - padX - rightX);

        const int lh = qMin(h - 4, ls.height());
        const int ch = qMin(h - 4, cs.height());
        const int rh = qMin(h - 4, rs.height());

        m_left->setGeometry(padX, (h - lh) / 2, leftW, lh);
        m_center->setGeometry(cx, (h - ch) / 2, cw, ch);
        m_right->setGeometry(rightX, (h - rh) / 2, rightW, rh);
        m_layingOut = false;
    }

    QWidget *m_left = nullptr;
    QWidget *m_center = nullptr;
    QWidget *m_right = nullptr;
    bool m_layingOut = false;
};

class ManualTimingSpinBox final : public QDoubleSpinBox
{
public:
    explicit ManualTimingSpinBox(QWidget *parent = nullptr)
        : QDoubleSpinBox(parent)
    {
        setFocusPolicy(Qt::StrongFocus);
        setKeyboardTracking(false);
        setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
        if (QLineEdit *le = lineEdit())
            le->installEventFilter(this);
    }

    void stepBy(int steps) override
    {
        if (steps == 0) return;
        if (lineEdit() && lineEdit()->isModified())
            interpretText();
        const double v = value();
        const Qt::KeyboardModifiers mods = QApplication::keyboardModifiers();
        double step = qMax(0.001, singleStep());
        if (mods & Qt::ControlModifier)
            step = qMax(0.001, step * 0.1);
        else if (mods & Qt::ShiftModifier)
            step = qMin(10000.0, step * 5.0);

        double target = (steps > 0)
            ? (std::floor(v / step + 1e-6) + double(steps)) * step
            : (std::ceil(v / step - 1e-6) + double(steps)) * step;
        if (std::fabs(target) < 1e-9) target = 0.0;
        target = qBound(minimum(), target, maximum());
        if (std::fabs(target - v) < 1e-9) {
            const bool canMove = (steps > 0) ? (v < maximum() - 1e-9) : (v > minimum() + 1e-9);
            if (canMove)
                target = qBound(minimum(), v + double(steps) * step, maximum());
        }
        const double scale = std::pow(10.0, decimals());
        target = std::round(target * scale) / scale;
        if (std::fabs(target) < 1e-9) target = 0.0;
        setValue(target);
    }

protected:
    void wheelEvent(QWheelEvent *e) override
    {
        const bool focused = hasFocus() || (lineEdit() && lineEdit()->hasFocus());
        if (!focused) {
            e->ignore();
            return;
        }
        QDoubleSpinBox::wheelEvent(e);
    }

    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Escape) {
            if (QLineEdit *le = lineEdit()) {
                const QSignalBlocker b(le);
                le->setText(prefix() + textFromValue(value()) + suffix());
                le->setModified(false);
            }
            clearFocus();
            e->accept();
            return;
        }
        if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
            interpretText();
            if (hasFocus() || (lineEdit() && lineEdit()->hasFocus()))
                clearFocus();
            else
                emit editingFinished();
            e->accept();
            return;
        }
        QDoubleSpinBox::keyPressEvent(e);
    }

    bool eventFilter(QObject *watched, QEvent *e) override
    {
        QLineEdit *le = lineEdit();
        if (watched == le && le) {
            if (e->type() == QEvent::FocusIn) {
                auto *fe = static_cast<QFocusEvent *>(e);
                if (fe->reason() == Qt::MouseFocusReason)
                    m_selectAllOnRelease = true;
            } else if (e->type() == QEvent::MouseButtonRelease && m_selectAllOnRelease) {
                m_selectAllOnRelease = false;
                if (!le->hasSelectedText())
                    selectAll();
            } else if (e->type() == QEvent::FocusOut) {
                m_selectAllOnRelease = false;
            }
        }
        return QDoubleSpinBox::eventFilter(watched, e);
    }

private:
    bool m_selectAllOnRelease = false;
};

class SpectrumPane final : public QWidget
{
public:
    SpectrumPane(QGroupBox *controls, FftPanel *plot)
        : m_side(new QTabWidget(this)),
          m_summary(new PowerQualitySummary(nullptr)),
          m_controlsPage(new AutoFitScrollArea(controls, true, m_side)),
          m_summaryPage(new AutoFitScrollArea(m_summary, false, m_side)),
          m_plot(plot), m_layout(new QVBoxLayout(this))
    {
        m_layout->setContentsMargins(4, 4, 4, 4);
        m_layout->setSpacing(6);
        m_side->setObjectName(QStringLiteral("spectrumSideTabs"));
        m_side->setDocumentMode(true);
        m_side->setTabBarAutoHide(true);
        m_side->setStyleSheet(QStringLiteral(
            "QTabWidget#spectrumSideTabs::pane { border:none; background:transparent; margin-top:2px; }"
            "QTabWidget#spectrumSideTabs QTabBar::tab { padding:3px 10px; font-size:11px; }"));
        m_side->addTab(m_controlsPage, QStringLiteral("频谱设置"));
        m_summaryPage->hide();
        m_layout->addWidget(m_side, 0, Qt::AlignTop);
        m_layout->addWidget(plot, 1);
        plot->setAutoHideWhenDisabled(false);
        connect(m_side, &QTabWidget::currentChanged, this, [this](int) { syncTabPolicies(); });
        connect(plot, &FftPanel::powerQualityUpdated, m_summary,
                [this](const ScopeMeasureResult &r, const QString &source, const QString &unit, double rate) {
                    m_summary->setReading(r, source, unit, rate, m_plot->traceColor());
                });
        syncTabPolicies();
    }

    void setPowerQualityEnabled(bool enabled)
    {
        const int tab = m_side->indexOf(m_summaryPage);
        if (enabled && tab < 0) {
            m_side->insertTab(0, m_summaryPage, QStringLiteral("电源品质"));
            m_side->setCurrentWidget(m_summaryPage);
        } else if (!enabled && tab >= 0) {
            m_side->removeTab(tab);
        }
        syncTabPolicies();
        updateDirection();
        m_plot->setPowerQualityEnabled(enabled);
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        updateDirection();
    }

private:
    void syncTabPolicies()
    {
        for (int i = 0; i < m_side->count(); ++i) {
            QWidget *page = m_side->widget(i);
            const bool active = (i == m_side->currentIndex());
            page->setSizePolicy(QSizePolicy::Preferred,
                                active ? QSizePolicy::Preferred : QSizePolicy::Ignored);
        }
        m_side->updateGeometry();
    }

    void updateDirection()
    {
        const bool hasPowerSummary = (m_side->count() > 1);
        // 宽度充足时统一将设置/电源品质栏缩窄放左侧，无论是否开启电源品质或向下拖矮，右侧频谱图都占满 100% 高度
        const bool sideBySide = width() >= (hasPowerSummary ? 580 : 620);
        const auto direction = sideBySide ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom;
        m_side->setMinimumWidth(sideBySide ? 304 : 0);
        m_side->setMaximumWidth(sideBySide ? 316 : QWIDGETSIZE_MAX);
        m_side->setSizePolicy(sideBySide ? QSizePolicy::Fixed : QSizePolicy::Expanding,
                              sideBySide ? QSizePolicy::Expanding : QSizePolicy::Preferred);
        m_layout->setAlignment(m_side, sideBySide ? Qt::Alignment() : Qt::Alignment(Qt::AlignTop));
        if (direction != m_layout->direction())
            m_layout->setDirection(direction);
    }

    QTabWidget *m_side;
    PowerQualitySummary *m_summary;
    AutoFitScrollArea *m_controlsPage;
    AutoFitScrollArea *m_summaryPage;
    FftPanel *m_plot;
    QBoxLayout *m_layout;
};

} // namespace

QDockWidget *MainWindow::createDock(const QString &objectName,
                                    const QString &title,
                                    Qt::DockWidgetArea area,
                                    QWidget *content,
                                    DockTitleBar *&titleBarOut,
                                    bool defaultVisible)
{
    auto *dock = new QDockWidget(title, this);
    dock->setObjectName(objectName);
    dock->setFeatures(QDockWidget::DockWidgetClosable |
                      QDockWidget::DockWidgetMovable |
                      QDockWidget::DockWidgetFloatable);
    dock->setAllowedAreas(Qt::AllDockWidgetAreas);
    dock->setWidget(content);

    titleBarOut = new DockTitleBar(dock, title, dock);
    dock->setTitleBarWidget(titleBarOut);
    addDockWidget(area, dock);
    dock->setVisible(defaultVisible);
    return dock;
}

void MainWindow::setupUi()
{
    setDockOptions(QMainWindow::AllowNestedDocks |
                   QMainWindow::AllowTabbedDocks |
                   QMainWindow::AnimatedDocks);
    setTabPosition(Qt::RightDockWidgetArea, QTabWidget::North);
    setTabPosition(Qt::BottomDockWidgetArea, QTabWidget::North);
    setCorner(Qt::TopLeftCorner, Qt::TopDockWidgetArea);
    setCorner(Qt::TopRightCorner, Qt::TopDockWidgetArea);
    setCorner(Qt::BottomLeftCorner, Qt::LeftDockWidgetArea);
    setCorner(Qt::BottomRightCorner, Qt::RightDockWidgetArea);

    // 1. 中央永恒波形画布（示波与回放共享所有四周停靠窗）
    m_stack = new QStackedWidget(this);
    setCentralWidget(m_stack);

    m_liveCaptureBox = new QWidget(m_stack);
    auto *liveLay = new QVBoxLayout(m_liveCaptureBox);
    liveLay->setContentsMargins(2, 2, 2, 2);
    liveLay->setSpacing(2);
    setupLiveRecordingBanner(liveLay);
    m_plotArea = new PlotArea(m_model, m_liveCaptureBox);
    liveLay->addWidget(m_plotArea, 1);
    m_livePage = m_liveCaptureBox;
    m_stack->addWidget(m_livePage);

    m_replayCaptureBox = new QWidget(m_stack);
    auto *repLay = new QVBoxLayout(m_replayCaptureBox);
    repLay->setContentsMargins(2, 2, 2, 2);
    repLay->setSpacing(3);
    m_replayPlotArea = new PlotArea(m_replayModel, m_replayCaptureBox);
    repLay->addWidget(m_replayPlotArea, 1);
    m_replayTimelineBar = new ReplayTimelineBar(m_replayCaptureBox);
    repLay->addWidget(m_replayTimelineBar, 0);
    m_replayPage = m_replayCaptureBox;
    m_stack->addWidget(m_replayPage);

    // 2. 通道管理 / 回放浏览左侧内容
    m_channelsDockStack = new QStackedWidget(this);
    m_channelSidebar = new ChannelSidebarWidget(m_model, m_channelsDockStack);
    m_channelSidebar->setMinimumWidth(268);
    m_chTree = m_channelSidebar->treeWidget();
    m_channelsDockStack->addWidget(m_channelSidebar);

    m_fileReplayPane = new QWidget(this);
    auto *fileLay = new QVBoxLayout(m_fileReplayPane);
    fileLay->setContentsMargins(6, 6, 6, 6);
    fileLay->setSpacing(6);
    auto *fileBar = new QHBoxLayout;
    fileBar->setSpacing(4);
    auto *fileBackBtn = new QPushButton(QStringLiteral("返回实时采集"), m_fileReplayPane);
    fileBackBtn->setMinimumHeight(25);
    auto *fileOpenBtn = new QPushButton(QStringLiteral("打开文件"), m_fileReplayPane);
    fileOpenBtn->setMinimumHeight(25);
    for (auto *b : {fileBackBtn, fileOpenBtn}) {
        b->setStyleSheet(QStringLiteral(
            "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
            " border-radius:2px; padding:3px 8px; }"
            "QPushButton:hover { border-color:#39A5C8; color:#EAF6FC; }"));
    }
    connect(fileBackBtn, &QPushButton::clicked, this, [this]() { m_stack->setCurrentWidget(m_livePage); });
    connect(fileOpenBtn, &QPushButton::clicked, this, &MainWindow::openReplay);
    fileBar->addWidget(fileBackBtn, 1);
    fileBar->addWidget(fileOpenBtn);
    fileLay->addLayout(fileBar);

    m_fileReplayInfoLabel = new QLabel(QStringLiteral("未加载回放文件"), m_fileReplayPane);
    m_fileReplayInfoLabel->setWordWrap(true);
    m_fileReplayInfoLabel->setStyleSheet(QStringLiteral(
        "color:#8598AE; background:#0F1722; border:1px solid #1E2B3D; border-radius:2px; padding:4px 6px;"));
    fileLay->addWidget(m_fileReplayInfoLabel);

    m_replayTree = new QTreeWidget(m_fileReplayPane);
    m_replayTree->setHeaderLabel(QStringLiteral("文件回放通道"));
    m_replayTree->setRootIsDecorated(false);
    m_replayTree->setUniformRowHeights(true);
    connect(m_replayTree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int) {
        const int ch = item->data(0, Qt::UserRole).toInt();
        m_replayModel->setChannelVisible(ch, item->checkState(0) == Qt::Checked);
        quint32 mask = 0;
        for (int visible : m_replayModel->visibleChannels()) mask |= 1u << visible;
        m_replayPlotArea->applyChannelMask(mask);
        if (m_replayParamPanel) m_replayParamPanel->refreshCursorSources();
        refreshFocusVerticalUi();
        updateMeasurements();
    });
    connect(m_replayTree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *cur, QTreeWidgetItem *) {
        if (!cur) return;
        bool ok = false;
        const int ch = cur->data(0, Qt::UserRole).toInt(&ok);
        if (!ok || ch < 0 || ch >= m_replayModel->numChannels()) return;
        if (auto *plot = m_replayPlotArea->activeWidget()) plot->setFocusChannel(ch);
        refreshFocusVerticalUi();
    });
    fileLay->addWidget(m_replayTree, 1);

    m_replayBrowser = new QStackedWidget(m_channelsDockStack);
    m_replayBrowser->setMinimumWidth(308);
    m_replayBrowser->addWidget(m_fileReplayPane);
    m_recordPanel = new RecordReplayPanel(m_replayBrowser);
    m_recordPanel->bindDevice(m_comm);
    connect(m_recordPanel, &RecordReplayPanel::remoteSourceRequested, this, [this](bool http) {
        if (http) openHttpRecord();
        else openStoredRecord();
    });
    m_recordPanel->bindArea(m_replayPlotArea);
    m_recordPanel->bindTimelineBar(m_replayTimelineBar);
    m_recordPanel->setLiveChannelNameProvider([this]() {
        std::array<QString, 32> names{};
        if (m_model) {
            for (int ch = 0; ch < qMin(32, m_model->numChannels()); ++ch)
                names[size_t(ch)] = m_model->channelInfo(ch).alias.trimmed();
        }
        return names;
    });
    if (QWidget *hdrBar = m_recordPanel->screenHeaderBar()) {
        hdrBar->setParent(m_replayCaptureBox);
        repLay->insertWidget(0, hdrBar, 0);
        hdrBar->hide();
    }
    m_replayBrowser->addWidget(m_recordPanel);
    connect(m_replayBrowser, &QStackedWidget::currentChanged, this, [this](int) {
        if (m_recordPanel && m_recordPanel->screenHeaderBar())
            m_recordPanel->screenHeaderBar()->setVisible(m_replayBrowser->currentWidget() == m_recordPanel);
    });
    m_channelsDockStack->addWidget(m_replayBrowser);

    // 3. 构建实时与回放共用的面板容器
    m_quickBar = new ScopeQuickBar(this);
    m_channelQuickPopup = new ChannelQuickPopup(this);
    m_addChannelQuickPopup = new AddChannelQuickPopup(this);

    connect(m_channelQuickPopup, &ChannelQuickPopup::channelModified, this, [this](int ch) {
        if (m_channelSidebar) m_channelSidebar->syncFromModel();
        refreshFocusVerticalUi();
        refreshScopeSummary();
        if (currentPlotArea()) {
            for (WaveformWidget *plot : currentPlotArea()->widgets()) {
                if (!plot) continue;
                plot->clearPersistence();
                plot->refreshCursorReadouts();
                plot->update();
            }
        }
        if (!m_fftDock->isHidden() && currentModel()->fftConfig().enabled)
            currentFftPanel()->refreshSpectrum();
        updateMeasurements();
        scheduleSerialDecode();
        if (currentModel() == m_model && ch == m_model->trigSource() && canLiveReconfigure())
            scheduleLiveReconfigure();
    });
    connect(m_channelQuickPopup, &ChannelQuickPopup::disableChannelRequested, this, [this](int ch) {
        WaveformModel *model = currentModel();
        if (!model || ch < 0 || ch >= model->numChannels()) return;
        if (model == m_model && m_running && m_sessionArchive) return;
        model->setChannelEnabled(ch, false);
        model->setChannelVisible(ch, false);
        if (auto *plot = activePlot())
            plot->setChannelMask(plot->channelMask() & ~(1u << ch));
        if (model == m_model && m_channelSidebar) m_channelSidebar->syncFromModel();
        refreshFocusVerticalUi();
        refreshScopeSummary();
        updateCaptureTiming();
        updateMeasurements();
        if (model == m_model && canLiveReconfigure()) scheduleLiveReconfigure();
    });
    connect(m_channelQuickPopup, &ChannelQuickPopup::openFullSidebarRequested, this, [this](int ch) {
        if (m_channelsDock) {
            m_channelsDock->show();
            m_channelsDock->raise();
        }
        if (currentModel() == m_model && m_channelSidebar && ch >= 0 && ch < m_model->numChannels())
            m_channelSidebar->setSelectedChannel(ch);
    });
    connect(m_addChannelQuickPopup, &AddChannelQuickPopup::toggleChannelRequested, this, [this](int ch, bool enable) {
        WaveformModel *model = currentModel();
        WaveformWidget *plot = activePlot();
        if (!model || !plot || ch < 0 || ch >= model->numChannels()) return;
        if (model == m_model && m_running && m_sessionArchive) return;
        if (enable) {
            model->setChannelEnabled(ch, true);
            model->setChannelVisible(ch, true);
            plot->setChannelMask(plot->channelMask() | (1u << ch));
            plot->setFocusChannel(ch);
        } else {
            plot->setChannelMask(plot->channelMask() & ~(1u << ch));
            if (model == m_model) {
                // 若所有分屏都未显示该通道，则同步关闭该通道采集
                bool anyShown = false;
                for (WaveformWidget *w : m_plotArea->widgets()) {
                    if (w && (w->channelMask() & (1u << ch))) { anyShown = true; break; }
                }
                if (!anyShown) {
                    model->setChannelEnabled(ch, false);
                    model->setChannelVisible(ch, false);
                }
            } else {
                model->setChannelVisible(ch, false);
            }
        }
        if (model == m_model && m_channelSidebar) m_channelSidebar->syncFromModel();
        if (auto *pp = currentParamPanel()) pp->refreshCursorSources();
        refreshFocusVerticalUi();
        refreshScopeSummary();
        updateCaptureTiming();
        updateMeasurements();
        scheduleSerialDecode();
        if (model == m_model && canLiveReconfigure()) scheduleLiveReconfigure();
    });
    m_axisScaleFlyout = new AxisScaleFlyoutPopup(this);
    connect(m_axisScaleFlyout, &AxisScaleFlyoutPopup::timeBaseChanged, this, &MainWindow::applyTimeBaseMs);
    connect(m_axisScaleFlyout, &AxisScaleFlyoutPopup::horizontalOffsetChanged, this, &MainWindow::applyHorizontalOffsetMs);
    connect(m_axisScaleFlyout, &AxisScaleFlyoutPopup::resetT0Requested, this, &MainWindow::resetT0ToCenter);
    connect(m_axisScaleFlyout, &AxisScaleFlyoutPopup::verticalScaleChanged, this, [this](double vdiv) {
        applyActiveVerticalScale(vdiv, false);
    });
    connect(m_axisScaleFlyout, &AxisScaleFlyoutPopup::verticalOffsetChanged, this, [this](double off) {
        applyActiveVerticalOffset(off, false);
    });

    m_measureDockStack = new QStackedWidget(this);
    m_measurePanel = new MeasurePanel(m_measureDockStack);
    m_replayMeasurePanel = new MeasurePanel(m_measureDockStack);
    m_measureDockStack->addWidget(m_measurePanel);
    m_measureDockStack->addWidget(m_replayMeasurePanel);

    m_paramPanel = new ParameterPanel(this);
    m_replayParamPanel = new ParameterPanel(this);
    m_acqDispDockStack = new QStackedWidget(this);
    m_acqDispDockStack->addWidget(m_paramPanel->acqDisplayPane());
    m_acqDispDockStack->addWidget(m_replayParamPanel->acqDisplayPane());

    m_fftPanel = new FftPanel(m_model, this);
    m_replayFftPanel = new FftPanel(m_replayModel, this);
    m_replayFftPanel->setSampleProvider([this](int ch, int maxPoints, double *outRate, QString *outHint) -> QVector<double> {
        if (m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel) {
            if (WaveformWidget *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr) {
                bool bucketed = false;
                const QVector<double> vals = plot->visibleRecordPhysicalSamples(ch, maxPoints, outRate, &bucketed, true);
                if (bucketed && outHint)
                    *outHint = QStringLiteral("当前视窗为概览降采样，请放大至原始样点后查看频谱");
                return vals;
            }
            if (outRate) *outRate = 0.0;
            return {};
        }
        return m_replayModel->recentPhysicalSamples(ch, maxPoints, outRate, true);
    });
    auto bindFrequencyRange = [this](FftPanel *fft, WaveformModel *model, ParameterPanel *params) {
        connect(fft, &FftPanel::frequencyRangeChanged, this, [model, params](double startHz, double stopHz) {
            auto cfg = model->fftConfig();
            cfg.startHz = startHz;
            cfg.stopHz = stopHz;
            model->setFftConfig(cfg);
            params->syncFftUi(cfg);
        });
    };
    bindFrequencyRange(m_fftPanel, m_model, m_paramPanel);
    bindFrequencyRange(m_replayFftPanel, m_replayModel, m_replayParamPanel);
    auto makeStack = [this](QWidget *live, QWidget *replay) {
        auto *stack = new QStackedWidget(this);
        stack->addWidget(live);
        stack->addWidget(replay);
        return stack;
    };
    m_mathDockStack = makeStack(m_paramPanel->mathPane(), m_replayParamPanel->mathPane());
    m_cursorDockStack = makeStack(m_paramPanel->cursorPane(), m_replayParamPanel->cursorPane());
    m_fftDockStack = makeStack(new SpectrumPane(m_paramPanel->fftGroup(), m_fftPanel),
                               new SpectrumPane(m_replayParamPanel->fftGroup(), m_replayFftPanel));

    m_protocolPanel = new ProtocolPanel(this);
    m_replayProtocolPanel = new ProtocolPanel(this);
    m_protocolDockWidget = new ProtocolDockWidget(m_protocolPanel, m_replayProtocolPanel, this);

    // 4. 创建可停靠及浮动的工作台窗口（顶部操控栏整合主控、模式、分屏、网络、采集会话与快捷条，支持一键收起与浮动）
    m_topConsoleBox = new QWidget(this);
    m_topConsoleBox->setObjectName(QStringLiteral("topConsoleBox"));
    m_topConsoleBox->setAttribute(Qt::WA_StyledBackground, true);
    m_topConsoleBox->setStyleSheet(QStringLiteral("QWidget#topConsoleBox { background:#0B111B; }"));
    auto *topConsoleLay = new QVBoxLayout(m_topConsoleBox);
    topConsoleLay->setContentsMargins(0, 0, 0, 0);
    topConsoleLay->setSpacing(0);

    m_paramsCollapseBox = new QWidget(m_topConsoleBox);
    m_paramsCollapseBox->setObjectName(QStringLiteral("topParamsCollapseBox"));
    auto *paramsLay = new QVBoxLayout(m_paramsCollapseBox);
    paramsLay->setContentsMargins(0, 0, 0, 0);
    paramsLay->setSpacing(0);
    m_quickBar->hide(); // 第三行垂直/水平条已移入波形区通道标签与时基/触发标签，保留实例兼容控制接口
    paramsLay->addWidget(m_quickBar);
    topConsoleLay->addWidget(m_paramsCollapseBox);

    m_generalDock = createDock(QStringLiteral("dockGeneral"), QStringLiteral("顶部操控栏"),
                               Qt::TopDockWidgetArea, m_topConsoleBox, m_generalDockTitle, true);
    m_generalDock->setAllowedAreas(Qt::TopDockWidgetArea | Qt::BottomDockWidgetArea);
    connect(m_quickBar, &ScopeQuickBar::compactHeightChanged, this, [this](int) {
        syncTopConsoleGeometry();
    });
    connect(m_generalDock, &QDockWidget::dockLocationChanged, m_topConsoleBox, [this](Qt::DockWidgetArea) {
        syncTopConsoleGeometry();
    });
    connect(m_generalDock, &QDockWidget::topLevelChanged, m_topConsoleBox, [this](bool) {
        syncTopConsoleGeometry();
    });
    connect(m_generalDock, &QDockWidget::visibilityChanged, m_topConsoleBox, [this](bool) {
        syncTopConsoleCornerUi();
    });
    m_channelsDock = createDock(QStringLiteral("dockChannels"), QStringLiteral("通道管理"),
                                Qt::LeftDockWidgetArea, m_channelsDockStack, m_channelsDockTitle, true);
    m_measureDock = createDock(QStringLiteral("dockMeasure"), QStringLiteral("测量表"),
                               Qt::BottomDockWidgetArea, m_measureDockStack, m_measureDockTitle, true);
    m_acqDispDock = createDock(QStringLiteral("dockAcqDisplay"), QStringLiteral("采集·显示"),
                               Qt::RightDockWidgetArea, m_acqDispDockStack, m_acqDispDockTitle, false);
    m_mathDock = createDock(QStringLiteral("dockMath"), QStringLiteral("运算"),
                            Qt::RightDockWidgetArea, m_mathDockStack, m_mathDockTitle, false);
    m_fftDock = createDock(QStringLiteral("dockFft"), QStringLiteral("FFT 频谱"),
                           Qt::BottomDockWidgetArea, m_fftDockStack, m_fftDockTitle, false);
    m_eyePanel = new EyeDiagramDock(this);
    m_eyeDock = createDock(QStringLiteral("dockEye"), QStringLiteral("眼图分析"),
                           Qt::BottomDockWidgetArea, m_eyePanel, m_eyeDockTitle, false);
    connect(m_eyePanel, &EyeDiagramDock::samplesRequested, this, [this]() {
        const bool stored = currentModel() == m_replayModel && m_replayBrowser->currentWidget() == m_recordPanel;
        m_eyePanel->analyzeWindow(currentModel(), activePlot(),
                                  stored ? m_recordPanel->activeReplayRecord() : nullptr);
    });
    for (auto *model : {m_model, m_replayModel})
        connect(model, &WaveformModel::channelConfigChanged, m_eyePanel, &EyeDiagramDock::requestRefresh);
    connect(m_recordPanel, &RecordReplayPanel::windowDataUpdated, m_eyePanel, &EyeDiagramDock::requestRefresh);
    connect(m_recordPanel, &RecordReplayPanel::activePlotConfigured, m_eyePanel, &EyeDiagramDock::requestRefresh);
    connect(m_replayBrowser, &QStackedWidget::currentChanged, m_eyePanel, &EyeDiagramDock::requestRefresh);
    m_cursorDock = createDock(QStringLiteral("dockCursor"), QStringLiteral("光标"),
                              Qt::RightDockWidgetArea, m_cursorDockStack, m_cursorDockTitle, false);
    m_protocolDock = createDock(QStringLiteral("dockProtocol"), QStringLiteral("协议解码"),
                                Qt::BottomDockWidgetArea, m_protocolDockWidget, m_protocolDockTitle, false);

    m_measureAct = m_measureDock->toggleViewAction();
    m_protocolAct = m_protocolDock->toggleViewAction();

    resizeDocks({m_generalDock}, {82}, Qt::Vertical);
    resizeDocks({m_channelsDock}, {326}, Qt::Horizontal);
    resizeDocks({m_measureDock}, {192}, Qt::Vertical);
    resizeDocks({m_acqDispDock}, {320}, Qt::Horizontal);
    resizeDocks({m_protocolDock}, {248}, Qt::Vertical);

    for (QDockWidget *dock : {m_measureDock, m_mathDock, m_fftDock, m_eyeDock, m_cursorDock, m_protocolDock}) {
        connect(dock, &QDockWidget::visibilityChanged, this, &MainWindow::syncAnalysisDocks);
    }

    // 5. 左侧通道树信号接线
    connect(m_channelSidebar, &ChannelSidebarWidget::channelEnabledToggled, this,
            [this](int ch, bool checked) {
        if (m_running && m_sessionArchive) {
            m_channelSidebar->syncChannelRow(ch);
            statusBar()->showMessage(QStringLiteral("存储记录运行中，请先停止记录再修改采集通道"), 4000);
            return;
        }
        if (checked) {
            if (auto *plot = m_plotArea->activeWidget()) {
                plot->setChannelMask(plot->channelMask() | (1u << ch));
                plot->setFocusChannel(ch);
            }
        }
        m_model->setChannelEnabled(ch, checked);
        m_model->setChannelVisible(ch, checked);
        if (m_paramPanel) m_paramPanel->refreshCursorSources();
        refreshFocusVerticalUi();
        refreshScopeSummary();
        updateCaptureTiming();
        updateMeasurements();
        if (m_storageController && m_storageController->lastStorageInfo().valid)
            updateStorageUi();
        if (canLiveReconfigure()) scheduleLiveReconfigure();
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelRangeChanged, this, [this](int ch, double range) {
        sendChannelConfig(ch, rangeVppToCode(range), m_model->isChannelEnabled(ch));
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelCouplingChanged, this, [this](int, CouplingMode) {
        if (canLiveReconfigure()) scheduleLiveReconfigure();
        if (!m_fftDock->isHidden() && currentModel() == m_model && m_model->fftConfig().enabled)
            m_fftPanel->refreshSpectrum();
        updateMeasurements();
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelImpedanceChanged, this, [this](int ch, bool imp50) {
        m_model->setChannelImp50Ohm(ch, imp50);
        if (canLiveReconfigure()) scheduleLiveReconfigure();
        updateMeasurements();
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelProbeChanged, this,
            [this](int ch, double oldProbe, double newProbe, const QString &) {
        if (ch == m_model->trigSource() && oldProbe > 0.0 && std::fabs(newProbe - oldProbe) > 1e-9) {
            const double scaledTrig = qBound(-1000000.0, m_model->trigLevel() * (newProbe / oldProbe), 1000000.0);
            m_model->setTrigLevel(scaledTrig);
            if (m_plotArea) m_plotArea->applyTriggerLevel(scaledTrig);
            if (m_paramPanel) {
                m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()), m_model->trigSource(),
                                            static_cast<int>(m_model->trigEdge()), scaledTrig);
            }
            refreshQuickBarTriggerUi();
        }
        refreshFocusVerticalUi();
        if (m_plotArea) {
            for (WaveformWidget *plot : m_plotArea->widgets()) {
                if (!plot) continue;
                plot->refreshCursorReadouts();
                plot->update();
            }
        }
        if (!m_fftDock->isHidden() && currentModel() == m_model && m_model->fftConfig().enabled)
            m_fftPanel->refreshSpectrum();
        updateMeasurements();
        if (ch == m_model->trigSource() && canLiveReconfigure()) scheduleLiveReconfigure();
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelFrontendChanged, this, [this](int ch) {
        if (!m_fftDock->isHidden() && currentModel() == m_model && m_model->fftConfig().enabled)
            m_fftPanel->refreshSpectrum();
        updateMeasurements();
        if (ch == m_model->trigSource() && canLiveReconfigure()) scheduleLiveReconfigure();
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelDisplayVerticalChanged, this, [this](int ch, double, double) {
        if (auto *plot = m_plotArea->activeWidget()) {
            if (plot->focusChannel() == ch) refreshFocusVerticalUi();
            plot->update();
        }
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::coaxVerticalScaleChanged, this, [this](double vdiv) {
        applyActiveVerticalScale(vdiv, true);
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::coaxVerticalOffsetChanged, this, [this](double off) {
        applyActiveVerticalOffset(off, true);
    });
    connect(m_channelSidebar, &ChannelSidebarWidget::channelSelected, this, [this](int ch) {
        if (auto *plot = m_plotArea->activeWidget()) plot->setFocusChannel(ch);
        refreshFocusVerticalUi();
    });

    // 6. 回放浏览器信号接线
    connect(m_recordPanel, &RecordReplayPanel::measurementChanged, this, &MainWindow::updateMeasurements);
    connect(m_recordPanel, &RecordReplayPanel::storageInfoChanged, this, [this]() {
        refreshDeviceStorageInfo(false);
    });
    const auto syncProtocolTime = [this] {
        auto *plot = m_replayPlotArea->activeWidget();
        auto *record = plot ? plot->replayRecord() : nullptr;
        const bool showUtc = m_stack->currentWidget() == m_replayPage &&
            m_replayBrowser->currentWidget() == m_recordPanel && m_recordPanel->isAbsoluteTimeMode();
        if (m_replayProtocolPanel)
            m_replayProtocolPanel->setBaseEpochNs(showUtc && record && record->hasAbsoluteTime()
                                                  ? record->baseUtcEpochNsForT0() : -1);
    };
    connect(m_stack, &QStackedWidget::currentChanged, this, syncProtocolTime);
    connect(m_recordPanel, &RecordReplayPanel::activePlotConfigured, this, syncProtocolTime);
    connect(m_recordPanel, &RecordReplayPanel::absoluteTimeModeChanged, this, [this](bool, qint64 base) {
        if (m_replayProtocolPanel) m_replayProtocolPanel->setBaseEpochNs(m_stack->currentWidget() == m_replayPage ? base : -1);
    });
    connect(m_recordPanel, &RecordReplayPanel::activePlotConfigured, this, [this]() {
        syncReplayChannelAliasesFromActiveRecord();
        if (m_protocolController) {
            auto *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr;
            auto *rec = (plot && plot->isRecordReplay()) ? plot->replayRecord() : nullptr;
            if (rec)
                m_protocolController->onReplayRecordChanged(rec->info.directory, rec->info.recordId, rec->round);
            else
                m_protocolController->onReplayRecordChanged(QString(), 0ULL, 0u);
        }
        if (m_replayPlotArea->activeWidget()) {
            m_replayParamPanel->refreshCursorSources();
            m_replayParamPanel->syncCursorUiFromWidget();
            syncQuickCursorMode();
        }
        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        refreshScopeSummary();
    });
    connect(m_recordPanel, &RecordReplayPanel::windowDataUpdated, this, [this]() {
        if (!m_fftDock->isHidden() && currentModel() == m_replayModel && m_replayModel->fftConfig().enabled)
            m_replayFftPanel->refreshSpectrum();
        if (m_replayParamPanel) m_replayParamPanel->syncCursorUiFromWidget();
        if (m_replayMeasurePanel && m_replayMeasurePanel->isCursorReadoutMode())
            updateMeasurements();
        if (m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel)
            scheduleSerialDecode();
    });
    connect(m_replayBrowser, &QStackedWidget::currentChanged, this, [this](int) {
        if (m_protocolController && m_replayBrowser->currentWidget() != m_recordPanel)
            m_protocolController->onReplayRecordChanged(QString(), 0ULL, 0u);
        updateAcquisitionControls();
        updateMeasurements();
        scheduleSerialDecode();
    });
    connect(m_recordPanel, &RecordReplayPanel::returnToAcquisition, this,
            [this]() { m_stack->setCurrentWidget(m_livePage); });
    connect(m_recordPanel, &RecordReplayPanel::exportStatus, this, [this](const QString &message) {
        statusBar()->showMessage(message, 6000);
        appendLog(message);
    });
    connect(m_recordPanel, &RecordReplayPanel::shareRootSelected, this, [this](const QString &uncPath) {
        QString clean = QDir::fromNativeSeparators(uncPath.trimmed());
        while (clean.endsWith(QLatin1Char('/')) && clean.size() > 2) clean.chop(1);
        m_sharePath = clean;
        m_acqController->setSharePath(m_sharePath);
        QSettings().setValue(QStringLiteral("network/share"), m_sharePath);
        updateConnectionUI(m_comm->connectionState());
        if (m_storageController) m_storageController->clearStorageInfo();
        refreshDeviceStorageInfo(false);
    });
    connect(m_recordPanel, &RecordReplayPanel::requestScanShares, this, [this]() {
        refreshRemoteShares();
        statusBar()->showMessage(QStringLiteral("正在扫描 %1 上的设备共享目录...").arg(m_deviceAddress), 3000);
    });
    connect(m_recordPanel, &RecordReplayPanel::continuityCheckRequested,
            this, &MainWindow::openContinuityCheckDialog);

    // 7. 测量表与独立协议停靠窗接线
    if (m_measurePanel && m_measurePanel->rangeCombo()) {
        m_measurePanel->rangeCombo()->setObjectName(QStringLiteral("measureRange"));
        m_measureRangeCombo = m_measurePanel->rangeCombo();
    }
    for (auto *mp : {m_measurePanel, m_replayMeasurePanel}) {
        connect(mp, &MeasurePanel::metricsChanged, this, &MainWindow::updateMeasurements);
        connect(mp, &MeasurePanel::dualConfigChanged, this, &MainWindow::updateMeasurements);
        connect(mp, &MeasurePanel::enableTimeCursorRequested, this, &MainWindow::enableTimeCursorForMeasurement);
        connect(mp, &MeasurePanel::statusNotice, this, [this](const QString &msg) {
            if (statusBar()) statusBar()->showMessage(msg, 3500);
        });
        connect(mp, &MeasurePanel::metricCalloutRequested, this,
                [this](int ch, MeasureMetric metric, bool active) {
            if (WaveformWidget *w = activePlot()) {
                if (active) {
                    w->setMeasurementCallout(ch, metric, true);
                    ScopeToast::showToast(
                        this,
                        QStringLiteral("已在 CH%1 波形标出「%2」测量基准线（再次单击该单元格可关闭）")
                            .arg(ch).arg(ScopeDsp::metricName(metric)),
                        ScopeToast::Level::Info, 2600);
                } else {
                    w->clearMeasurementCallout();
                }
            }
        });
    }
    auto bindMeasurePeerSync = [this](MeasurePanel *src, MeasurePanel *dst) {
        if (!src) return;
        connect(src, &MeasurePanel::rangeIndexChanged, this, [this, src, dst](int index) {
            if (dst && dst->rangeCombo()->currentIndex() != index) {
                const QSignalBlocker b(dst);
                dst->setTableMode(static_cast<MeasureTableMode>(index));
            }
            if (m_recordPanel) {
                m_recordPanel->setMeasurementRange(index);
                if (src->usesCursorPair())
                    m_recordPanel->setMeasurementCursors(src->resolvedStartCursor(), src->resolvedEndCursor());
            }
            updateMeasurements();
        });
        connect(src, &MeasurePanel::cursorSelectionChanged, this, [this, src, dst]() {
            if (dst) {
                const QSignalBlocker b(dst);
                dst->setCursorBinding(src->preferredSingleCursor(), src->followLastCursor(),
                                      src->preferredStartCursor(), src->preferredEndCursor());
            }
            if (m_recordPanel && src->usesCursorPair())
                m_recordPanel->setMeasurementCursors(src->preferredStartCursor(), src->preferredEndCursor());
            updateMeasurements();
        });
    };
    bindMeasurePeerSync(m_measurePanel, m_replayMeasurePanel);
    bindMeasurePeerSync(m_replayMeasurePanel, m_measurePanel);

    if (m_protocolDockWidget && m_protocolController) {
        auto syncMonitorCfg = [this]() {
            if (m_errorMonitor && m_errorMonitor->isRunning() && m_protocolController) {
                m_errorMonitor->updateProtocolConfig(
                    m_protocolController->activeBus(),
                    m_protocolController->config(),
                    m_protocolController->spiConfig(),
                    m_protocolController->currentGenericBusFullConfig());
            }
        };
        auto syncLiveNyquistHint = [this]() {
            if (!m_protocolDockWidget || !m_protocolController) return;
            if (m_stack && m_stack->currentWidget() != m_livePage) return;
            const double sr = selectedSampleRateHz();
            if (sr <= 0.0) return;
            const ProtocolBusKind bus = m_protocolController->activeBus();
            if (bus == ProtocolBusKind::Serial)
                m_protocolDockWidget->setSerialOversampleInfo(sr, m_protocolController->config().baudRate);
            else if (isGenericBusKind(bus))
                m_protocolDockWidget->setBusOversampleInfo(bus, sr);
        };

        connect(m_protocolDockWidget, &ProtocolDockWidget::serialConfigChanged, this,
                [this, syncMonitorCfg, syncLiveNyquistHint](SerialDecoderConfig cfg) {
            cfg.enabled = !m_protocolDock->isHidden() && m_reservedDecodeBus == DecodeBus::Serial;
            m_protocolController->setConfig(cfg, false);
            syncMonitorCfg();
            syncLiveNyquistHint();
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::spiConfigChanged, this,
                [this, syncMonitorCfg](SpiDecoderConfig cfg) {
            cfg.enabled = !m_protocolDock->isHidden() && m_reservedDecodeBus == DecodeBus::Spi;
            m_protocolController->setSpiConfig(cfg, false);
            syncMonitorCfg();
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::i2cConfigChanged, this,
                [this, syncMonitorCfg, syncLiveNyquistHint](I2cDecoderConfig cfg) {
            cfg.enabled = !m_protocolDock->isHidden() && m_reservedDecodeBus == DecodeBus::I2c;
            m_protocolController->setI2cConfig(cfg, false);
            syncMonitorCfg();
            syncLiveNyquistHint();
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::canConfigChanged, this,
                [this, syncMonitorCfg, syncLiveNyquistHint](CanDecoderConfig cfg) {
            cfg.enabled = !m_protocolDock->isHidden() && m_reservedDecodeBus == DecodeBus::Can;
            m_protocolController->setCanConfig(cfg, false);
            syncMonitorCfg();
            syncLiveNyquistHint();
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::arinc429ConfigChanged, this,
                [this, syncMonitorCfg, syncLiveNyquistHint](Arinc429DecoderConfig cfg) {
            cfg.enabled = !m_protocolDock->isHidden() && m_reservedDecodeBus == DecodeBus::Arinc429;
            m_protocolController->setArinc429Config(cfg, false);
            syncMonitorCfg();
            syncLiveNyquistHint();
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::mil1553ConfigChanged, this,
                [this, syncMonitorCfg, syncLiveNyquistHint](Mil1553DecoderConfig cfg) {
            cfg.enabled = !m_protocolDock->isHidden() && m_reservedDecodeBus == DecodeBus::Mil1553;
            m_protocolController->setMil1553Config(cfg, false);
            syncMonitorCfg();
            syncLiveNyquistHint();
        });
        connect(m_protocolController, &ProtocolDecodeController::softTriggerHit, this,
                [this](ProtocolBusKind bus, double startMs, double endMs, int frameIdx, const QString &summary) {
            if (!m_running || m_recordingMode || (m_errorMonitor && m_errorMonitor->isRunning()))
                return;
            startStop();
            if (WaveformWidget *w = m_plotArea ? m_plotArea->activeWidget() : nullptr) {
                if (bus == ProtocolBusKind::Spi) {
                    w->setSelectedSpiWord(frameIdx);
                    if (m_protocolPanel) m_protocolPanel->selectSpiWord(frameIdx);
                } else if (bus == ProtocolBusKind::Serial) {
                    w->setSelectedSerialFrame(frameIdx);
                    if (m_protocolPanel) m_protocolPanel->selectFrame(frameIdx);
                } else {
                    w->setSelectedBusFrame(frameIdx);
                    if (m_protocolPanel) m_protocolPanel->selectBusFrame(frameIdx);
                }
                w->focusTimeRangeMs(startMs, endMs);
            }
            statusBar()->showMessage(QStringLiteral("协议软触发命中即停：%1").arg(summary), 5000);
            ScopeToast::showToast(this, QStringLiteral("协议软触发命中：%1").arg(summary),
                                  ScopeToast::Level::Warning, 3600);
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::busAutoThresholdRequested,
                m_protocolController, &ProtocolDecodeController::handleAutoThreshold);
        connect(m_protocolDockWidget, &ProtocolDockWidget::serialAutoThresholdRequested,
                m_protocolController, &ProtocolDecodeController::handleAutoThreshold);
        connect(m_protocolDockWidget, &ProtocolDockWidget::spiAutoThresholdRequested,
                m_protocolController, &ProtocolDecodeController::handleAutoThreshold);
        connect(m_protocolDockWidget, &ProtocolDockWidget::serialAutoBaudRequested,
                m_protocolController, &ProtocolDecodeController::handleAutoBaud);
        connect(m_protocolDockWidget, &ProtocolDockWidget::serialFullRecordDecodeRequested, this, [this]() {
            if (m_protocolController) m_protocolController->startFullRecordDecode(false);
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::serialFullRecordForceReparseRequested, this, [this]() {
            if (m_protocolController) m_protocolController->startFullRecordDecode(true);
        });
        connect(m_protocolDockWidget, &ProtocolDockWidget::serialFullRecordCancelRequested,
                m_protocolController, &ProtocolDecodeController::cancelFullRecordDecode);
        connect(m_protocolDockWidget, &ProtocolDockWidget::exportResultsRequested, this,
                [this](QWidget *anchor) {
            if (ProtocolPanel *pp = currentProtocolPanel())
                pp->showExportMenu(anchor);
        });

        if (m_errorMonitor) {
            connect(m_errorMonitor, &ProtocolErrorMonitor::runningChanged,
                    m_protocolDockWidget, &ProtocolDockWidget::setMonitorRunning);
            connect(m_errorMonitor, &ProtocolErrorMonitor::statsUpdated,
                    m_protocolDockWidget, &ProtocolDockWidget::updateMonitorStats);
            connect(m_errorMonitor, &ProtocolErrorMonitor::eventCaptured, this,
                    [this](const ProtocolErrorEvent &ev) {
                if (m_protocolDockWidget) m_protocolDockWidget->appendMonitorEvent(ev);
                statusBar()->showMessage(
                    QStringLiteral("异常监控已抓捕 #%1：%2（已存为标准记录 %3）")
                        .arg(ev.eventIndex).arg(ev.summary).arg(ev.recordId), 5000);
            });
            connect(m_errorMonitor, &ProtocolErrorMonitor::monitorError, this,
                    [this](const QString &msg) {
                statusBar()->showMessage(QStringLiteral("异常监控提示：%1").arg(msg), 5000);
            });
            connect(m_errorMonitor, &ProtocolErrorMonitor::softTriggerStopRequested, this,
                    [this](ProtocolBusKind /*bus*/, const QString & /*errType*/, const QString &summary) {
                if (m_running && !m_recordingMode) {
                    startStop();
                    if (m_protocolController) m_protocolController->scheduleDecode();
                }
                statusBar()->showMessage(
                    QStringLiteral("异常监控命中即停：%1（已自动定格示波并保存前后片段）").arg(summary), 5000);
            });

            connect(m_protocolDockWidget, &ProtocolDockWidget::monitorToggleRequested, this,
                    [this](bool start) {
                if (!m_errorMonitor) return;
                if (!start) {
                    m_errorMonitor->stop();
                    statusBar()->showMessage(QStringLiteral("已停止示波模式协议异常监控"), 3000);
                    return;
                }
                QString err;
                const ProtocolBusKind bus = m_protocolController->activeBus();
                const bool ok = m_errorMonitor->start(
                    m_model, bus, m_protocolController->config(), m_protocolController->spiConfig(),
                    m_protocolDockWidget->monitorConfig(), &err,
                    m_protocolController->currentGenericBusFullConfig());
                if (!ok) {
                    QMessageBox::warning(this, QStringLiteral("无法启动异常监控"), err);
                } else {
                    statusBar()->showMessage(
                        QStringLiteral("示波异常监控已启动（正常零落盘，命中异常自动保存前后波形片段）"), 4000);
                }
            });

            connect(m_protocolDockWidget, &ProtocolDockWidget::monitorSimulateErrorRequested, this, [this]() {
                if (!m_errorMonitor || !m_model) return;
                const ProtocolBusKind bus = m_protocolController->activeBus();
                if (!m_errorMonitor->isRunning()) {
                    QString err;
                    if (!m_errorMonitor->start(m_model, bus,
                                               m_protocolController->config(),
                                               m_protocolController->spiConfig(),
                                               m_protocolDockWidget->monitorConfig(), &err,
                                               m_protocolController->currentGenericBusFullConfig())) {
                        QMessageBox::warning(this, QStringLiteral("模拟测试启动失败"), err);
                        return;
                    }
                }
                QString err;
                if (!m_errorMonitor->injectSimulatedError(m_model, &err)) {
                    QMessageBox::warning(this, QStringLiteral("模拟注入失败"), err);
                    return;
                }
                const quint32 reqMask = isGenericBusKind(bus)
                    ? m_protocolController->currentGenericBusFullConfig().requiredChannelMask()
                    : ((bus == ProtocolBusKind::Spi)
                        ? m_protocolController->spiConfig().requiredChannelMask()
                        : m_protocolController->config().requiredChannelMask());
                if (WaveformWidget *w = m_plotArea ? m_plotArea->activeWidget() : nullptr) {
                    w->setChannelMask(w->channelMask() | reqMask);
                    w->update();
                }
                m_protocolController->scheduleDecode();
                statusBar()->showMessage(
                    QStringLiteral("已向示波画布注入含协议错误的模拟波形，监控器正在自动抓取并保存..."), 4000);
            });

            connect(m_protocolDockWidget, &ProtocolDockWidget::monitorReplayEventRequested, this,
                    [this](const QString &recordDir, ProtocolBusKind busKind) {
                QString err;
                const QString tdmsPath = QDir(recordDir).filePath(QStringLiteral("capture.tdms"));
                bool opened = false;
                if (QFileInfo::exists(tdmsPath)) {
                    opened = openReplayFile(tdmsPath, &err);
                } else if (QFileInfo(recordDir).isFile() && TdmsReader::isTdmsFile(recordDir)) {
                    opened = openReplayFile(recordDir, &err);
                } else {
                    // 兼容历史 v2 目录格式异常抓捕
                    opened = openStoredRecordAt(recordDir, 0, true, &err);
                }
                if (!opened) {
                    QMessageBox::warning(this, QStringLiteral("无法打开异常片段"), err);
                    return;
                }
                DecodeBus targetBus = DecodeBus::Serial;
                QString targetLabel = QStringLiteral("串口");
                switch (busKind) {
                case ProtocolBusKind::Spi:
                    targetBus = DecodeBus::Spi; targetLabel = QStringLiteral("SPI"); break;
                case ProtocolBusKind::I2c:
                    targetBus = DecodeBus::I2c; targetLabel = QStringLiteral("I²C"); break;
                case ProtocolBusKind::Can:
                    targetBus = DecodeBus::Can; targetLabel = QStringLiteral("CAN"); break;
                case ProtocolBusKind::Arinc429:
                    targetBus = DecodeBus::Arinc429; targetLabel = QStringLiteral("ARINC 429"); break;
                case ProtocolBusKind::Mil1553:
                    targetBus = DecodeBus::Mil1553; targetLabel = QStringLiteral("MIL-STD-1553B"); break;
                case ProtocolBusKind::Serial:
                default:
                    break;
                }
                selectDecodeBus(targetBus, targetLabel);
                if (m_protocolController)
                    m_protocolController->scheduleDecode();
                statusBar()->showMessage(
                    QStringLiteral("已打开异常抓捕波形（T=0 已对齐异常发生时刻，可放大或全段解码核验）"), 5000);
            });

            connect(m_protocolDockWidget, &ProtocolDockWidget::monitorExportLogRequested, this, [this]() {
                if (!m_errorMonitor) return;
                if (m_errorMonitor->events().isEmpty()) {
                    QMessageBox::information(this, QStringLiteral("暂无捕获事件"),
                                             QStringLiteral("本次监控会话尚未捕获到异常事件。"));
                    return;
                }
                const QString path = QFileDialog::getSaveFileName(
                    this, QStringLiteral("导出异常监控捕获总表"),
                    QStringLiteral("error_monitor_summary.csv"),
                    QStringLiteral("CSV 文件 (*.csv)"));
                if (path.isEmpty()) return;
                QString err;
                if (!m_errorMonitor->exportSessionLogCsv(path, &err))
                    QMessageBox::warning(this, QStringLiteral("导出失败"), err);
            });

            connect(m_protocolDockWidget, &ProtocolDockWidget::monitorClearEventsRequested, this, [this]() {
                if (m_errorMonitor) m_errorMonitor->clearEvents();
                if (m_protocolDockWidget) m_protocolDockWidget->clearMonitorEvents();
            });
        }
    }

    auto bindProtoJump = [this](ProtocolPanel *pp, PlotArea *area) {
        if (!pp || !area) return;
        QObject::connect(pp, &ProtocolPanel::jumpToTimeRangeRequested, area,
                         [this, area](double startMs, double endMs, int frameIdx) {
            if (WaveformWidget *w = area->activeWidget()) {
                if (m_reservedDecodeBus == DecodeBus::Spi)
                    w->setSelectedSpiWord(frameIdx);
                else if (m_reservedDecodeBus == DecodeBus::Serial)
                    w->setSelectedSerialFrame(frameIdx);
                else
                    w->setSelectedBusFrame(frameIdx);
                w->focusTimeRangeMs(startMs, endMs);
            }
        });
    };
    bindProtoJump(m_protocolPanel, m_plotArea);
    bindProtoJump(m_replayProtocolPanel, m_replayPlotArea);

    // 8. 激活屏变化 -> 绑定右侧面板与常规快捷条
    connect(m_plotArea, &PlotArea::activeChanged, this, [this](WaveformWidget *w) {
        if (!w) return;
        const bool timeScaleChanged = !qFuzzyCompare(1.0 + w->timeScaleMs(), 1.0 + m_lastLiveTimeScaleMs);
        m_lastLiveTimeScaleMs = w->timeScaleMs();
        m_paramPanel->bindWidget(w);
        m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()),
                                    m_model->trigSource(),
                                    static_cast<int>(m_model->trigEdge()),
                                    m_model->trigLevel());
        m_paramPanel->syncPulseRangeUi(m_model->pulseMinUs(), m_model->pulseMaxUs());
        m_paramPanel->setTrigStateText(effectiveTrigStateText());
        m_paramPanel->syncAcqDisplayUi(m_model->acqProcessMode(), m_model->averageCount(),
                                       w->traceRenderMode(), w->persistenceMs(),
                                       w->xyEnabled(), w->xyChannelX(), w->xyChannelY(),
                                       m_autoRollEnabled);
        m_paramPanel->syncMathUi(m_model->mathConfig());
        m_paramPanel->syncFftUi(m_model->fftConfig());
        syncRefButtonsUi();
        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        refreshQuickBarTriggerUi();
        syncQuickCursorMode();
        updateTriggerControls();
        refreshScopeSummary();
        if (timeScaleChanged && canLiveReconfigure()) {
            int keepLen = 0, keepOff = 0;
            if ((m_finiteAcquisition && !m_recordingMode && !activeHardwareCoversScopeView(keepLen, keepOff)) ||
                (!m_singleCapture && m_finiteAcquisition != triggeredAcquisition())) {
                scheduleLiveReconfigure();
            }
        }
        updateMeasurements();
    });
    connect(m_plotArea, &PlotArea::activeHorizontalPanFinished, this, [this](WaveformWidget *) {
        if (m_recordingMode) return;
        updateCaptureTiming();
        int keepLen = 0, keepOff = 0;
        if (canLiveReconfigure() && m_finiteAcquisition && !activeHardwareCoversScopeView(keepLen, keepOff))
            scheduleLiveReconfigure(60);
    });

    connect(m_replayPlotArea, &PlotArea::activeChanged, this, [this](WaveformWidget *w) {
        if (!w) return;
        m_replayParamPanel->bindWidget(w);
        w->setTriggerLevelEditable(m_replayBrowser->currentWidget() != m_recordPanel &&
                                   m_replayModel->captureEndMs() <= 0);
        m_replayModel->setTrigLevel(w->triggerLevel());
        m_replayParamPanel->syncTriggerUi(static_cast<int>(m_replayModel->trigMode()),
                                          m_replayModel->trigSource(),
                                          static_cast<int>(m_replayModel->trigEdge()),
                                          m_replayModel->trigLevel());
        m_replayParamPanel->setTrigStateText(QStringLiteral("REPLAY"));
        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        refreshQuickBarTriggerUi();
        syncQuickCursorMode();
        refreshScopeSummary();
    });

    connect(m_plotArea, &PlotArea::widgetsAboutToBeDestroyed, m_paramPanel, &ParameterPanel::clearBinding);
    connect(m_replayPlotArea, &PlotArea::widgetsAboutToBeDestroyed, m_replayParamPanel, &ParameterPanel::clearBinding);
    connect(m_plotArea, &PlotArea::channelLabelModeChanged, this, [this](WaveformWidget::ChannelLabelMode mode) {
        applyChannelLabelMode(mode, true);
    });
    connect(m_replayPlotArea, &PlotArea::channelLabelModeChanged, this, [this](WaveformWidget::ChannelLabelMode mode) {
        applyChannelLabelMode(mode, true);
    });

    // 9. 触发设置双向接线（ParameterPanel <-> Model <-> ScopeQuickBar）
    auto applyTrigMode = [this](bool live, int m) {
        WaveformModel *model = live ? m_model : m_replayModel;
        ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel;
        model->setTrigMode(static_cast<TrigMode>(qBound(0, m, 2)));
        panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                             static_cast<int>(model->trigEdge()), model->trigLevel());
        refreshQuickBarTriggerUi();
        if (live) {
            updateTriggerControls();
            scheduleLiveReconfigure();
        }
    };
    auto applyTrigPolicy = [this](bool automatic) {
        if (m_running && m_sessionArchive) return;
        if (m_recordingMode) m_storageAutoTrigger = automatic;
        else {
            m_scopeAutoTrigger = automatic;
            m_scopeTriggerPolicyChosen = true;
        }
        updateTriggerControls();
        scheduleLiveReconfigure();
    };
    auto applyTrigSource = [this](bool live, int ch) {
        WaveformModel *model = live ? m_model : m_replayModel;
        ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel;
        model->setTrigSource(ch);
        panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                             static_cast<int>(model->trigEdge()), model->trigLevel());
        refreshQuickBarTriggerUi();
        refreshScopeSummary();
        if (live) scheduleLiveReconfigure();
    };
    auto applyTrigEdge = [this](bool live, int e) {
        WaveformModel *model = live ? m_model : m_replayModel;
        ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel;
        model->setTrigEdge(static_cast<TrigEdge>(e));
        panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                             static_cast<int>(model->trigEdge()), model->trigLevel());
        refreshQuickBarTriggerUi();
        if (live) scheduleLiveReconfigure();
    };
    auto applyTrigLevel = [this](bool live, double v) {
        WaveformModel *model = live ? m_model : m_replayModel;
        ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel;
        PlotArea *area = live ? m_plotArea : m_replayPlotArea;
        model->setTrigLevel(v);
        if (live || panel->scopeAll()) area->applyTriggerLevel(v);
        else if (WaveformWidget *w = panel->bound()) w->setTriggerLevel(v);
        panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                             static_cast<int>(model->trigEdge()), v);
        refreshQuickBarTriggerUi();
        if (live) scheduleLiveReconfigure();
    };
    auto applyPulseWidth = [this](bool live, double minUs, double maxUs) {
        WaveformModel *model = live ? m_model : m_replayModel;
        ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel;
        model->setPulseWidthRangeUs(minUs, maxUs);
        panel->syncPulseRangeUi(minUs, maxUs);
        refreshQuickBarTriggerUi();
        if (live) scheduleLiveReconfigure();
    };

    connect(m_paramPanel, &ParameterPanel::requestTrigModeChanged, this,
            [applyTrigMode](int m) { applyTrigMode(true, m); });
    connect(m_paramPanel, &ParameterPanel::requestTriggerPolicyChanged, this, applyTrigPolicy);
    connect(m_paramPanel, &ParameterPanel::requestForceTrigger, this, &MainWindow::forceTrigger);
    connect(m_paramPanel, &ParameterPanel::requestHalfTriggerLevel, this, &MainWindow::applyHalfTriggerLevel);
    connect(m_paramPanel, &ParameterPanel::requestTrigSourceChanged, this,
            [applyTrigSource](int ch) { applyTrigSource(true, ch); });
    connect(m_paramPanel, &ParameterPanel::requestTrigEdgeChanged, this,
            [applyTrigEdge](int e) { applyTrigEdge(true, e); });
    connect(m_paramPanel, &ParameterPanel::requestTrigLevelChanged, this,
            [applyTrigLevel](double v) { applyTrigLevel(true, v); });
    connect(m_paramPanel, &ParameterPanel::requestPulseWidthChanged, this,
            [applyPulseWidth](double mn, double mx) { applyPulseWidth(true, mn, mx); });

    connect(m_replayParamPanel, &ParameterPanel::requestTrigModeChanged, this,
            [applyTrigMode](int m) { applyTrigMode(false, m); });
    connect(m_replayParamPanel, &ParameterPanel::requestTrigSourceChanged, this,
            [applyTrigSource](int ch) { applyTrigSource(false, ch); });
    connect(m_replayParamPanel, &ParameterPanel::requestTrigEdgeChanged, this,
            [applyTrigEdge](int e) { applyTrigEdge(false, e); });
    connect(m_replayParamPanel, &ParameterPanel::requestTrigLevelChanged, this,
            [applyTrigLevel](double v) { applyTrigLevel(false, v); });
    connect(m_replayParamPanel, &ParameterPanel::requestHalfTriggerLevel, this, &MainWindow::applyHalfTriggerLevel);

    connect(m_model, &WaveformModel::trigStateChanged, this, [this](const QString &text) {
        if (!triggeredAcquisition() || m_stack->currentWidget() != m_livePage) return;
        if (m_running && m_repeatCapture && m_repeatHasTriggered && !m_stopping &&
            (text == QStringLiteral("WAIT") || text == QStringLiteral("等待触发"))) {
            startTriggerWaitHoldoff();
            return;
        }
        const QString eff = effectiveTrigStateText();
        m_paramPanel->setTrigStateText(eff);
        if (m_quickBar) m_quickBar->setTrigStateText(eff);
    });

    // 10. 常规快捷条 ScopeQuickBar 信号接线
    connect(m_quickBar, &ScopeQuickBar::requestRunStop, this, &MainWindow::startStop);
    connect(m_quickBar, &ScopeQuickBar::requestSingle, this, &MainWindow::singleShot);
    connect(m_quickBar, &ScopeQuickBar::requestAutoSet, this, &MainWindow::autoSet);
    connect(m_quickBar, &ScopeQuickBar::requestFitView, this, &MainWindow::fitReplayView);
    connect(m_quickBar, &ScopeQuickBar::requestSave, this, &MainWindow::exportTdms);
    connect(m_quickBar, &ScopeQuickBar::requestExportCsv, this, &MainWindow::exportCsv);
    connect(m_quickBar, &ScopeQuickBar::requestExportScreenshot, this, &MainWindow::exportScreenshot);
    connect(m_quickBar, &ScopeQuickBar::requestExportTestReport, this, &MainWindow::exportTestReport);
    connect(m_quickBar, &ScopeQuickBar::requestExportRecordSelection, this, [this]() {
        if (m_recordPanel) m_recordPanel->exportSelectionTdms();
    });
    connect(m_quickBar, &ScopeQuickBar::requestSavePreset, this, &MainWindow::savePreset);
    connect(m_quickBar, &ScopeQuickBar::requestLoadPreset, this, &MainWindow::loadPreset);
    connect(m_quickBar, &ScopeQuickBar::requestResetDefaults, this, &MainWindow::resetToDefaultConfig);

    connect(m_quickBar, &ScopeQuickBar::focusChannelSelected, this, [this](int ch) {
        if (auto *w = activePlot()) w->setFocusChannel(ch);
        if (m_stack && m_stack->currentWidget() == m_livePage &&
            ch >= 0 && ch < m_model->numChannels()) {
            m_channelSidebar->setSelectedChannel(ch);
        }
        refreshFocusVerticalUi();
    });
    connect(m_quickBar, &ScopeQuickBar::focusVerticalChanged, this, [this](double vdiv, double off) {
        WaveformWidget *w = activePlot();
        WaveformModel *model = currentModel();
        if (!w || !model) return;
        const int fch = w->focusChannel();
        if (fch >= 0 && fch < model->numChannels()) {
            model->setChannelDisplayScale(fch, vdiv);
            model->setChannelDisplayOffset(fch, off);
            if (model == m_model) m_channelSidebar->syncFromModel();
            w->clearPersistence();
            w->update();
            refreshScopeSummary();
        } else if (fch == WaveformModel::kMathChannelIndex) {
            MathConfig mc = model->mathConfig();
            mc.scalePerDiv = vdiv;
            mc.offsetVal = off;
            model->setMathConfig(mc);
            w->clearPersistence();
            w->update();
            refreshScopeSummary();
        }
    });
    connect(m_quickBar, &ScopeQuickBar::unifiedVerticalScaleChanged, this, [this](double vdiv) {
        applyActiveVerticalScale(vdiv, true);
    });
    connect(m_quickBar, &ScopeQuickBar::unifiedVerticalOffsetChanged, this, [this](double off) {
        applyActiveVerticalOffset(off, true);
    });
    connect(m_quickBar, &ScopeQuickBar::perChannelVerticalToggled, this, [this](bool perCh) {
        PlotArea *area = currentPlotArea();
        if (!area) return;
        for (auto *w : area->widgets())
            if (w) w->setPerChannelVertical(perCh);
        if (area == m_plotArea)
            m_channelSidebar->setPerChannelVerticalEnabled(perCh);
        refreshFocusVerticalUi();
    });
    connect(m_quickBar, &ScopeQuickBar::timeBaseChanged, this, &MainWindow::applyTimeBaseMs);
    connect(m_quickBar, &ScopeQuickBar::horizontalOffsetChanged, this, &MainWindow::applyHorizontalOffsetMs);
    connect(m_quickBar, &ScopeQuickBar::resetT0Requested, this, &MainWindow::resetT0ToCenter);
    connect(m_quickBar, &ScopeQuickBar::zoomToggled, this, [this](bool on) {
        if (WaveformWidget *w = activePlot()) {
            w->setZoomEnabled(on);
            refreshQuickBarHorizontalUi();
        }
    });

    connect(m_quickBar, &ScopeQuickBar::requestTrigModeChanged, this, [this, applyTrigMode](int m) {
        applyTrigMode(currentModel() == m_model, m);
    });
    connect(m_quickBar, &ScopeQuickBar::requestTriggerPolicyChanged, this, applyTrigPolicy);
    connect(m_quickBar, &ScopeQuickBar::requestTrigSourceChanged, this, [this, applyTrigSource](int ch) {
        applyTrigSource(currentModel() == m_model, ch);
    });
    connect(m_quickBar, &ScopeQuickBar::requestTrigEdgeChanged, this, [this, applyTrigEdge](int e) {
        applyTrigEdge(currentModel() == m_model, e);
    });
    connect(m_quickBar, &ScopeQuickBar::requestTrigLevelChanged, this, [this, applyTrigLevel](double v) {
        applyTrigLevel(currentModel() == m_model, v);
    });
    connect(m_quickBar, &ScopeQuickBar::requestPulseWidthChanged, this, [this, applyPulseWidth](double mn, double mx) {
        applyPulseWidth(currentModel() == m_model, mn, mx);
    });
    connect(m_quickBar, &ScopeQuickBar::requestForceTrigger, this, &MainWindow::forceTrigger);
    connect(m_quickBar, &ScopeQuickBar::requestHalfTriggerLevel, this, &MainWindow::applyHalfTriggerLevel);
    connect(m_quickBar, &ScopeQuickBar::requestCursorMode, this, [this](int mode) {
        if (mode == WaveformWidget::CursorOff) {
            m_cursorDock->hide();
        } else {
            setCursorMode(mode);
            m_cursorDock->show();
            m_cursorDock->raise();
        }
        syncQuickCursorMode();
    });
    connect(m_quickBar, &ScopeQuickBar::cursorPullToViewRequested, this, [this]() {
        if (WaveformWidget *w = activePlot()) {
            w->pullActiveCursorsToView();
            if (isScopeAll() && currentPlotArea())
                currentPlotArea()->applyCursorState(w->cursorState(), w);
            if (isCursorDrivenMeasureMode())
                updateMeasurements();
        }
    });
    connect(m_quickBar, &ScopeQuickBar::cursorSnapRequested, this, [this](CursorSnapTarget target) {
        if (WaveformWidget *w = activePlot()) {
            QString msg;
            if (!w->snapActiveCursorGroup(target, &msg)) {
                if (!msg.isEmpty()) statusBar()->showMessage(msg, 3500);
                return;
            }
            if (!msg.isEmpty()) statusBar()->showMessage(msg, 2500);
            if (isScopeAll() && currentPlotArea())
                currentPlotArea()->applyCursorState(w->cursorState(), w);
            if (isCursorDrivenMeasureMode())
                updateMeasurements();
        }
    });
    connect(m_quickBar, &ScopeQuickBar::openFullCursorPanelRequested, this, [this]() {
        m_cursorDock->show();
        m_cursorDock->raise();
    });

    // 11. 采集处理 / 显示 / 运算 / FFT / REF 接线
    connect(m_paramPanel, &ParameterPanel::acqProcessModeChanged, m_model, &WaveformModel::setAcqProcessMode);
    connect(m_paramPanel, &ParameterPanel::averageCountChanged, m_model, &WaveformModel::setAverageCount);
    connect(m_paramPanel, &ParameterPanel::resetAccumulationRequested, this, [this]() {
        m_model->resetAccumulation();
        m_model->rebuildCaptureProcessed(false);
        if (auto *w = activePlot()) w->update();
    });
    connect(m_paramPanel, &ParameterPanel::autoRollToggled, this, [this](bool on) {
        m_autoRollEnabled = on;
        for (WaveformWidget *p : m_plotArea->widgets())
            p->setRollActive(!triggeredAcquisition() && !m_recordingMode);
        updateAcquisitionControls();
        if (canLiveReconfigure() && !m_singleCapture && m_finiteAcquisition != triggeredAcquisition())
            scheduleLiveReconfigure();
    });
    connect(m_paramPanel, &ParameterPanel::traceRenderModeChanged, this, [this](TraceRenderMode mode) {
        for (auto *w : m_plotArea->widgets()) w->setTraceRenderMode(mode);
    });
    connect(m_paramPanel, &ParameterPanel::persistenceChanged, this, [this](int ms) {
        for (auto *w : m_plotArea->widgets()) w->setPersistenceMs(ms);
    });
    connect(m_paramPanel, &ParameterPanel::clearPersistenceRequested, this, [this]() {
        for (auto *w : m_plotArea->widgets()) w->clearPersistence();
    });
    connect(m_paramPanel, &ParameterPanel::xyModeChanged, this, [this](bool xy, int chX, int chY) {
        if (auto *w = m_paramPanel->bound()) w->setXyMode(xy, chX, chY);
        m_paramPanel->syncCursorUiFromWidget();
    });
    for (ParameterPanel *pp : {m_paramPanel, m_replayParamPanel}) {
        connect(pp, &ParameterPanel::axisTimeBaseChanged, this, &MainWindow::applyTimeBaseMs);
        connect(pp, &ParameterPanel::axisHorizontalOffsetChanged, this, &MainWindow::applyHorizontalOffsetMs);
        connect(pp, &ParameterPanel::axisResetT0Requested, this, &MainWindow::resetT0ToCenter);
        connect(pp, &ParameterPanel::axisVerticalScaleChanged, this, [this](double vdiv) {
            applyActiveVerticalScale(vdiv, false);
        });
        connect(pp, &ParameterPanel::axisVerticalOffsetChanged, this, [this](double off) {
            applyActiveVerticalOffset(off, false);
        });
    }
    connect(m_paramPanel, &ParameterPanel::mathConfigChanged, this, [this](MathConfig cfg) {
        cfg.enabled = m_model->mathConfig().enabled;
        m_model->setMathConfig(cfg);
        m_paramPanel->refreshCursorSources();
        m_paramPanel->syncCursorUiFromWidget();
        refreshFocusVerticalUi();
        updateMeasurements();
    });
    connect(m_paramPanel, &ParameterPanel::fftConfigChanged, this, [this](FftConfig cfg) {
        cfg.enabled = m_model->fftConfig().enabled;
        m_model->setFftConfig(cfg);
        m_fftPanel->setConfig(cfg);
    });
    connect(m_paramPanel, &ParameterPanel::refCaptureRequested, this, [this](int slot) {
        const int ch = activePlot() && activePlot()->focusChannel() < m_model->numChannels()
            ? activePlot()->focusChannel() : m_channelSidebar->selectedChannel();
        if (!m_model->captureRefWaveform(slot, qBound(0, ch, m_model->numChannels() - 1)))
            statusBar()->showMessage(QStringLiteral("暂无可冻结的波形数据"), 3000);
        syncRefButtonsUi();
        m_paramPanel->refreshCursorSources();
        m_paramPanel->syncCursorUiFromWidget();
    });
    connect(m_paramPanel, &ParameterPanel::refVisibleToggled, this, [this](int slot, bool on) {
        m_model->setRefVisible(slot, on);
        syncRefButtonsUi();
        m_paramPanel->refreshCursorSources();
        m_paramPanel->syncCursorUiFromWidget();
    });
    connect(m_paramPanel, &ParameterPanel::refClearRequested, this, [this](int slot) {
        m_model->clearRefWaveform(slot);
        syncRefButtonsUi();
        m_paramPanel->refreshCursorSources();
        m_paramPanel->syncCursorUiFromWidget();
    });

    // 回放参数接线
    connect(m_replayParamPanel, &ParameterPanel::traceRenderModeChanged, this, [this](TraceRenderMode mode) {
        for (auto *w : m_replayPlotArea->widgets()) w->setTraceRenderMode(mode);
    });
    connect(m_replayParamPanel, &ParameterPanel::xyModeChanged, this, [this](bool xy, int chX, int chY) {
        if (auto *w = m_replayParamPanel->bound()) w->setXyMode(xy, chX, chY);
        m_replayParamPanel->syncCursorUiFromWidget();
    });
    connect(m_replayParamPanel, &ParameterPanel::mathConfigChanged, this, [this](MathConfig cfg) {
        cfg.enabled = m_replayModel->mathConfig().enabled;
        m_replayModel->setMathConfig(cfg);
        m_replayParamPanel->refreshCursorSources();
        m_replayParamPanel->syncCursorUiFromWidget();
        refreshFocusVerticalUi();
        updateMeasurements();
    });
    connect(m_replayParamPanel, &ParameterPanel::fftConfigChanged, this, [this](FftConfig cfg) {
        cfg.enabled = m_replayModel->fftConfig().enabled;
        m_replayModel->setFftConfig(cfg);
        m_replayFftPanel->setConfig(cfg);
        m_recordPanel->setFftSamplePoints(cfg.enabled ? cfg.samplePoints : 0);
    });
    connect(m_replayParamPanel, &ParameterPanel::refCaptureRequested, this, [this](int slot) {
        auto *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr;
        const int ch = plot && plot->focusChannel() < m_replayModel->numChannels()
            ? plot->focusChannel() : 0;
        if (!m_replayModel->captureRefWaveform(slot, qBound(0, ch, m_replayModel->numChannels() - 1)))
            statusBar()->showMessage(QStringLiteral("暂无可冻结的波形数据"), 3000);
        syncRefButtonsUi();
        m_replayParamPanel->refreshCursorSources();
        m_replayParamPanel->syncCursorUiFromWidget();
    });
    connect(m_replayParamPanel, &ParameterPanel::refVisibleToggled, this, [this](int slot, bool on) {
        m_replayModel->setRefVisible(slot, on);
        syncRefButtonsUi();
        m_replayParamPanel->refreshCursorSources();
        m_replayParamPanel->syncCursorUiFromWidget();
    });
    connect(m_replayParamPanel, &ParameterPanel::refClearRequested, this, [this](int slot) {
        m_replayModel->clearRefWaveform(slot);
        syncRefButtonsUi();
        m_replayParamPanel->refreshCursorSources();
        m_replayParamPanel->syncCursorUiFromWidget();
    });

    connect(m_paramPanel, &ParameterPanel::requestCursorMode, this, &MainWindow::setCursorMode);
    connect(m_replayParamPanel, &ParameterPanel::requestCursorMode, this, &MainWindow::setCursorMode);

    auto bindCursorPanelSignals = [this](ParameterPanel *panel, PlotArea *area) {
        auto syncArea = [this, area](WaveformWidget *src) {
            if (isScopeAll() && area && src)
                area->applyCursorState(src->cursorState(), src);
        };
        connect(panel, &ParameterPanel::cursorGroupSelected, this, [panel, syncArea](int idx) {
            if (WaveformWidget *w = panel->bound()) {
                w->setActiveCursorGroupIndex(idx);
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorGroupAddRequested, this, [panel, syncArea]() {
            if (WaveformWidget *w = panel->bound()) {
                w->addCursorGroup();
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorGroupRemoveRequested, this, [this, panel, syncArea](int idx) {
            if (WaveformWidget *w = panel->bound()) {
                if (w->removeCursorGroup(idx)) {
                    syncArea(w);
                    if (isCursorDrivenMeasureMode())
                        updateMeasurements();
                }
            }
        });
        connect(panel, &ParameterPanel::cursorSourcesChanged, this,
                [panel, syncArea](int groupIdx, int srcA, int srcB, bool sameSource) {
            if (WaveformWidget *w = panel->bound()) {
                w->setCursorGroupSources(groupIdx, srcA, srcB, sameSource);
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorAnchorChanged, this, [panel, syncArea](CursorAnchor anchor) {
            if (WaveformWidget *w = panel->bound()) {
                w->setCursorAnchor(anchor);
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorLinkChanged, this, [panel, syncArea](int groupIdx, bool linked) {
            if (WaveformWidget *w = panel->bound()) {
                w->setCursorGroupLinkDelta(groupIdx, linked);
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorPullToViewRequested, this, [this, panel, syncArea]() {
            if (WaveformWidget *w = panel->bound()) {
                w->pullActiveCursorsToView();
                syncArea(w);
                if (isCursorDrivenMeasureMode())
                    updateMeasurements();
            }
        });
        connect(panel, &ParameterPanel::cursorSnapRequested, this, [this, panel, syncArea](CursorSnapTarget target) {
            if (WaveformWidget *w = panel->bound()) {
                QString msg;
                if (!w->snapActiveCursorGroup(target, &msg)) {
                    if (!msg.isEmpty()) statusBar()->showMessage(msg, 3500);
                    return;
                }
                if (!msg.isEmpty()) statusBar()->showMessage(msg, 2500);
                syncArea(w);
                if (isCursorDrivenMeasureMode())
                    updateMeasurements();
            }
        });
        connect(panel, &ParameterPanel::cursorTrackAllVisibleChanged, this, [panel, syncArea](bool on) {
            if (WaveformWidget *w = panel->bound()) {
                w->setTrackAllVisible(on);
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorReadoutCardToggled, this, [panel, syncArea](bool vis) {
            if (WaveformWidget *w = panel->bound()) {
                w->setCursorReadoutCardVisible(vis);
                syncArea(w);
            }
        });
        connect(panel, &ParameterPanel::cursorValueEdited, this, [this, panel, syncArea](int, int, bool isY, double) {
            if (WaveformWidget *w = panel->bound()) {
                syncArea(w);
                if (!isY && isCursorDrivenMeasureMode())
                    updateMeasurements();
            }
        });
    };
    bindCursorPanelSignals(m_paramPanel, m_plotArea);
    bindCursorPanelSignals(m_replayParamPanel, m_replayPlotArea);

    // 12. 实时/回放页切换 -> 停靠窗零跳动刷新内容栈
    connect(m_stack, &QStackedWidget::currentChanged, this, [this](int index) {
        updateAcquisitionControls();
        scheduleSerialDecode();
        if (auto *p = currentParamPanel()) {
            p->refreshCursorSources();
            p->syncCursorUiFromWidget();
        }
        syncAnalysisDocks();
        if (index != m_stack->indexOf(m_livePage)) {
            refreshFocusVerticalUi();
            refreshQuickBarHorizontalUi();
            refreshScopeSummary();
            return;
        }
        m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()),
                                    m_model->trigSource(),
                                    static_cast<int>(m_model->trigEdge()),
                                    m_model->trigLevel());
        m_paramPanel->setTrigStateText(effectiveTrigStateText());
        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        refreshQuickBarTriggerUi();
        refreshScopeSummary();
    });

    if (WaveformWidget *w = m_plotArea->activeWidget()) {
        m_paramPanel->bindWidget(w);
        m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()),
                                    m_model->trigSource(),
                                    static_cast<int>(m_model->trigEdge()),
                                    m_model->trigLevel());
        m_paramPanel->setTrigStateText(m_model->trigStateText());
    }
    if (WaveformWidget *w = m_replayPlotArea->activeWidget()) {
        m_replayParamPanel->bindWidget(w);
        m_replayParamPanel->setTrigStateText(QStringLiteral("REPLAY"));
    }

    auto bindPlotInteractions = [this](PlotArea *area) {
        const bool live = area == m_plotArea;
        WaveformModel *model = live ? m_model : m_replayModel;
        ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel;
        ProtocolPanel *pp = live ? m_protocolPanel : m_replayProtocolPanel;
        for (WaveformWidget *w : area->widgets()) {
            if (!w || m_cursorBound.contains(w)) continue;
            m_cursorBound.insert(w);
            w->setCursorOverlayEnabled(!m_cursorDock->isHidden());
            if (m_protocolController)
                m_protocolController->applyCurrentOverlayToWidget(w, live);
            connect(w, &WaveformWidget::serialFrameClicked, this, [pp](int frameIdx) {
                if (pp) pp->selectFrame(frameIdx);
            });
            connect(w, &WaveformWidget::spiWordClicked, this, [pp](int wordIdx) {
                if (pp) pp->selectSpiWord(wordIdx);
            });
            connect(w, &WaveformWidget::busFrameClicked, this, [pp](int frameIdx) {
                if (pp) pp->selectBusFrame(frameIdx);
            });
            connect(w, &WaveformWidget::cursorDragged, this,
                    [this, w](int cursorId, double rx, double ry) {
                        onWidgetCursorDragged(w, cursorId, rx, ry);
                    });
            connect(w, &WaveformWidget::cursorModeChanged, this, [this, w]() {
                if (w == activePlot()) {
                    syncQuickCursorMode();
                    if (isCursorDrivenMeasureMode()) updateMeasurements();
                }
            });
            connect(w, &WaveformWidget::cursorStateChanged, this, [this, w]() {
                if (w == activePlot() && isCursorDrivenMeasureMode())
                    updateMeasurements();
            });
            connect(w, &WaveformWidget::focusChannelChanged, this, [this, live](int ch) {
                if (live && ch >= 0 && ch < m_model->numChannels())
                    m_channelSidebar->setSelectedChannel(ch);
                refreshFocusVerticalUi();
            });
            connect(w, &WaveformWidget::channelBadgeDoubleClicked, this, [this, live](int ch) {
                if (ch == WaveformModel::kMathChannelIndex) {
                    m_mathDock->show();
                    m_mathDock->raise();
                    return;
                }
                if (m_channelsDock) {
                    m_channelsDock->setVisible(true);
                    m_channelsDock->raise();
                }
                if (live && ch >= 0 && ch < m_model->numChannels())
                    m_channelSidebar->setSelectedChannel(ch);
                refreshFocusVerticalUi();
            });
            connect(w, &WaveformWidget::zoomStateChanged, this, [this](bool, double) {
                refreshQuickBarHorizontalUi();
            });
            connect(w, &WaveformWidget::t0ResetRequested, this, &MainWindow::resetT0ToCenter);
            connect(w, &WaveformWidget::channelBadgePopupRequested, this,
                    [this, model, live](int ch, const QRect &globalAnchorRect) {
                if (ch == WaveformModel::kMathChannelIndex) {
                    if (m_mathDock) { m_mathDock->show(); m_mathDock->raise(); }
                    return;
                }
                if (m_channelQuickPopup && model && ch >= 0 && ch < model->numChannels()) {
                    const bool canHw = live && !(m_running && m_sessionArchive);
                    m_channelQuickPopup->openForChannel(model, ch, canHw, globalAnchorRect);
                }
            });
            connect(w, &WaveformWidget::addChannelBadgeClicked, this,
                    [this, w, model, live](const QRect &globalAnchorRect) {
                if (!m_addChannelQuickPopup || !model) return;
                const int maxCh = live
                    ? qBound(1, m_deviceAnalogChannels, model->numChannels())
                    : model->numChannels();
                const bool canEnable = !(live && m_running && m_sessionArchive);
                m_addChannelQuickPopup->openForModel(model, maxCh, w->channelMask(), canEnable, globalAnchorRect);
            });
            connect(w, &WaveformWidget::triggerBadgePopupRequested, this,
                    [this](const QRect &globalAnchorRect) {
                if (m_quickBar) m_quickBar->showTriggerFlyoutAt(globalAnchorRect);
            });
            connect(w, &WaveformWidget::maskViolationDetected, this,
                    [this, w, live](int sourceCh, quint64 failedFrames, quint64 failedPoints) {
                if (!live) return;
                if (w->maskStopOnViolation() && m_running && !m_recordingMode) {
                    startStop();
                    const QString msg = QStringLiteral("模板越界自动停机：CH%1 本帧 %2 点越界（累计 %3 帧 FAIL）")
                                            .arg(sourceCh).arg(failedPoints).arg(failedFrames);
                    statusBar()->showMessage(msg, 5000);
                    ScopeToast::showToast(this, msg, ScopeToast::Level::Error, 4200);
                }
            });
            connect(w, &WaveformWidget::triggerBadgeClicked, this, [this]() {
                if (m_acqDispDock) {
                    m_acqDispDock->show();
                    m_acqDispDock->raise();
                }
            });
            connect(w, &WaveformWidget::axisScaleBadgeClicked, this,
                    [this](WaveformWidget *plot, bool focusVertical) {
                showAxisScaleFlyout(plot, focusVertical);
            });
            connect(w, &WaveformWidget::trigLevelDragged, this, [this, area, model, panel, live](double volt) {
                model->setTrigLevel(volt);
                panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                                     static_cast<int>(model->trigEdge()), volt);
                refreshQuickBarTriggerUi();
                if (live || panel->scopeAll()) area->applyTriggerLevel(volt);
                if (live) scheduleLiveReconfigure();
            });
        }
    };
    for (PlotArea *area : {m_plotArea, m_replayPlotArea}) {
        bindPlotInteractions(area);
        connect(area, &PlotArea::widgetsAboutToBeDestroyed, this, [this, area]() {
            for (WaveformWidget *w : area->widgets()) m_cursorBound.remove(w);
        });
        connect(area, &PlotArea::activeChanged, this,
                [area, bindPlotInteractions](WaveformWidget *) { bindPlotInteractions(area); });
    }

    m_model->setTimeScaleMs(0.05);
    m_plotArea->applyTimeScale(0.05);
    m_plotArea->applyVerticalScale(1.0);
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    refreshQuickBarTriggerUi();

    m_refreshTimer = new QTimer(this);
    m_refreshTimer->setInterval(15);
    connect(m_refreshTimer, &QTimer::timeout, this, &MainWindow::onRefreshTimer);

    m_timeZoneMenu = new QMenu(QStringLiteral("显示时区"), this);
    populateTimeZoneMenu(m_timeZoneMenu);
    m_timeZoneBtn = new QToolButton(this);
    m_timeZoneBtn->setObjectName(QStringLiteral("timeZoneSelectorBtn"));
    m_timeZoneBtn->setPopupMode(QToolButton::InstantPopup);
    m_timeZoneBtn->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_timeZoneBtn->setMenu(m_timeZoneMenu);
    m_timeZoneBtn->setStyleSheet(QStringLiteral(
        "QToolButton#timeZoneSelectorBtn {"
        "  color:#9BB2C8; background:#0F1824; border:1px solid #26394E;"
        "  border-radius:10px; padding:1px 16px 1px 8px; font-size:11px;"
        "}"
        "QToolButton#timeZoneSelectorBtn:hover { color:#FFFFFF; border-color:#38BDF8; background:#16222F; }"
        "QToolButton#timeZoneSelectorBtn::menu-indicator {"
        "  subcontrol-origin:padding; subcontrol-position:right center; right:5px; width:8px;"
        "}"));
    statusBar()->addPermanentWidget(m_timeZoneBtn);

    m_timeSyncLabel = new QLabel(QStringLiteral("时间同步: 未连接"), this);
    m_timeSyncLabel->setObjectName(QStringLiteral("timeSyncStatusLabel"));
    m_timeSyncLabel->setStyleSheet(QStringLiteral(
        "QLabel#timeSyncStatusLabel { color:#8FA6BF; background:#0F1824; border:1px solid #26394E;"
        " border-radius:10px; padding:1px 9px; font-size:11px; }"));
    statusBar()->addPermanentWidget(m_timeSyncLabel);
    if (m_storageController) {
        auto *storeBtn = m_storageController->createStatusButton(this);
        storeBtn->setStyleSheet(QStringLiteral(
            "QToolButton { color:#9BB2C8; background:#0F1824; border:1px solid #26394E;"
            " border-radius:10px; padding:1px 9px; font-size:11px; font-family:\"Consolas\", monospace; }"
            "QToolButton:hover { color:#FFFFFF; border-color:#38BDF8; background:#16222F; }"));
        statusBar()->addPermanentWidget(storeBtn);
    }
}

void MainWindow::setupMenus()
{
    // 将菜单栏内联整合到顶部命令栏第一行，隐藏独立系统菜单栏行以节省垂直空间
    m_inlineMenuBar = new QMenuBar(this);
    m_inlineMenuBar->setObjectName(QStringLiteral("inlineMenuBar"));
    m_inlineMenuBar->setNativeMenuBar(false);
    m_inlineMenuBar->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    if (QMenuBar *sysMb = menuBar()) sysMb->hide();

    QMenu *fileMenu = m_inlineMenuBar->addMenu(QStringLiteral("文件"));
    fileMenu->addAction(QStringLiteral("打开回放..."), this, &MainWindow::openReplay);
    QMenu *remoteMenu = fileMenu->addMenu(QStringLiteral("打开设备记录"));
    remoteMenu->addAction(QStringLiteral("Samba 共享 (SMB 445)"), this, &MainWindow::openStoredRecord);
    remoteMenu->addAction(QStringLiteral("HTTP Range (:9088 免共享直连)"), this, &MainWindow::openHttpRecord);
    fileMenu->addAction(QStringLiteral("打开本地记录目录..."), this, &MainWindow::openLocalRecordDirectory);
    fileMenu->addSeparator();
    fileMenu->addAction(QStringLiteral("导出波形 (NI TDMS .tdms)..."), this, &MainWindow::exportTdms);
    fileMenu->addAction(QStringLiteral("导出表格 (CSV .csv)..."), this, &MainWindow::exportCsv);
    fileMenu->addAction(QStringLiteral("保存波形截图 (.png)..."), this, &MainWindow::exportScreenshot);
    fileMenu->addAction(QStringLiteral("生成测试报告 (.html)..."), this, &MainWindow::exportTestReport);
    fileMenu->addAction(QStringLiteral("导出设备记录的活动屏区间 (.tdms)..."), this, [this]() {
        if (m_stack->currentWidget() == m_replayPage && m_replayBrowser->currentWidget() == m_recordPanel)
            m_recordPanel->exportSelectionTdms();
        else
            statusBar()->showMessage(QStringLiteral("请先打开设备记录，再选择通道和时间区间"), 4000);
    });
    fileMenu->addSeparator();
    fileMenu->addAction(QStringLiteral("保存配置预设 (.json)..."), this, &MainWindow::savePreset);
    fileMenu->addAction(QStringLiteral("载入配置预设 (.json)..."), this, &MainWindow::loadPreset);
    fileMenu->addAction(QStringLiteral("恢复默认设置"), this, &MainWindow::resetToDefaultConfig);
    fileMenu->addSeparator();
    fileMenu->addAction(QStringLiteral("退出"), qApp, &QApplication::quit);

    QMenu *acqMenu = m_inlineMenuBar->addMenu(QStringLiteral("采集"));
    m_runAct = acqMenu->addAction(QStringLiteral("运行 / 停止"), this, &MainWindow::startStop, QKeySequence(Qt::Key_F5));
    addAction(m_runAct);
    m_singleAct = acqMenu->addAction(QStringLiteral("单次"), this, &MainWindow::singleShot);
    m_autoAct = acqMenu->addAction(QStringLiteral("自动设置"), this, &MainWindow::autoSet);
    acqMenu->addSeparator();
    acqMenu->addAction(QStringLiteral("保存当前参数为设备脱机默认"), this, &MainWindow::saveDeviceDefaultPreset);
    acqMenu->addSeparator();
    acqMenu->addAction(QStringLiteral("50% 触发电平"), this, &MainWindow::applyHalfTriggerLevel);
    acqMenu->addAction(QStringLiteral("回到 T0 (50% 预触发)"), this, &MainWindow::resetT0ToCenter);
    acqMenu->addSeparator();
    acqMenu->addAction(m_acqDispDock->toggleViewAction());

    // 顶栏功能菜单保留 Alt+V 快捷入口。
    m_viewMenu = m_inlineMenuBar->addMenu(QStringLiteral("视图"));
    const QList<QDockWidget *> orderedDocks = {
        m_generalDock, m_channelsDock, m_acqDispDock, m_mathDock,
        m_fftDock, m_eyeDock, m_measureDock
    };
    for (QDockWidget *dock : orderedDocks)
        m_viewMenu->addAction(dock->toggleViewAction());
    m_powerQualityAct = m_viewMenu->addAction(QStringLiteral("电源品质分析"));
    m_powerQualityAct->setCheckable(true);
    connect(m_powerQualityAct, &QAction::toggled, this, [this, openedFft = false](bool enabled) mutable {
        for (int i = 0; i < m_fftDockStack->count(); ++i)
            static_cast<SpectrumPane *>(m_fftDockStack->widget(i))->setPowerQualityEnabled(enabled);
        if (enabled) {
            openedFft = m_fftDock->isHidden();
            m_fftDock->show();
            m_fftDock->raise();
            if (!m_fftDock->isFloating() && dockWidgetArea(m_fftDock) == Qt::BottomDockWidgetArea) {
                if (openedFft) resizeDocks({m_fftDock}, {296}, Qt::Vertical);
                if (m_fftDock->width() < 800) resizeDocks({m_fftDock}, {800}, Qt::Horizontal);
            }
        } else if (openedFft) {
            openedFft = false;
            m_fftDock->hide();
        }
    });
    connect(m_fftDock, &QDockWidget::visibilityChanged, m_powerQualityAct, [this](bool visible) {
        if (visible) return;
        QTimer::singleShot(0, m_powerQualityAct, [this]() {
            if (m_fftDock->isHidden()) m_powerQualityAct->setChecked(false);
        });
    });
    addCursorMenu(m_viewMenu);
    addProtocolMenu(m_viewMenu);
    m_continuityCheckAct = m_viewMenu->addAction(
        QStringLiteral("波形连续性检测..."), this, &MainWindow::openContinuityCheckDialog);
    m_continuityCheckAct->setStatusTip(
        QStringLiteral("检测当前波形或存储记录是否存在跳变断点、斜率折点、平直卡死或采样率不足"));

    QMenu *maskMenu = m_viewMenu->addMenu(QStringLiteral("模板越界测试 (Mask Pass/Fail)"));
    m_maskEnableAct = maskMenu->addAction(QStringLiteral("启用模板越界判定"));
    m_maskEnableAct->setCheckable(true);
    connect(maskMenu, &QMenu::aboutToShow, this, [this]() {
        const WaveformWidget *w = activePlot();
        if (m_maskEnableAct) {
            const QSignalBlocker b(m_maskEnableAct);
            m_maskEnableAct->setChecked(w && w->isMaskTestEnabled());
        }
        if (m_maskStopOnFailAct) {
            const QSignalBlocker b(m_maskStopOnFailAct);
            m_maskStopOnFailAct->setChecked(w && w->maskStopOnViolation());
        }
    });
    connect(m_maskEnableAct, &QAction::triggered, this, [this](bool on) {
        WaveformWidget *w = activePlot();
        if (!w) return;
        if (on) {
            if (!w->isMaskTestEnabled() && !w->buildAutoMask(-1, 0.15, 0.35)) {
                m_maskEnableAct->setChecked(false);
                ScopeToast::showToast(this, QStringLiteral("当前焦点通道暂无有效样点，无法建立容差模板"),
                                      ScopeToast::Level::Warning, 2800);
                return;
            }
            w->setMaskTestEnabled(true);
            ScopeToast::showToast(this, QStringLiteral("已开启 Mask 模板越界合格判定"),
                                  ScopeToast::Level::Success, 2500);
        } else {
            w->setMaskTestEnabled(false);
            ScopeToast::showToast(this, QStringLiteral("已关闭 Mask 模板越界判定"),
                                  ScopeToast::Level::Info, 2000);
        }
    });
    maskMenu->addSeparator();
    maskMenu->addAction(QStringLiteral("按当前波形生成标准模板 (±0.15 div × ±0.35 div)"), this, [this]() {
        WaveformWidget *w = activePlot();
        if (!w || !w->buildAutoMask(-1, 0.15, 0.35)) {
            ScopeToast::showToast(this, QStringLiteral("请先采集或回放一段有效波形再生成模板"),
                                  ScopeToast::Level::Warning, 2800);
            return;
        }
        ScopeToast::showToast(this,
                              QStringLiteral("已为 CH%1 生成标准包络模板 (±0.15 div / ±0.35 div)")
                                  .arg(w->maskTestStats().sourceChannel),
                              ScopeToast::Level::Success, 2800);
    });
    maskMenu->addAction(QStringLiteral("按当前波形生成严苛模板 (±0.08 div × ±0.18 div)"), this, [this]() {
        WaveformWidget *w = activePlot();
        if (!w || !w->buildAutoMask(-1, 0.08, 0.18)) {
            ScopeToast::showToast(this, QStringLiteral("请先采集或回放一段有效波形再生成模板"),
                                  ScopeToast::Level::Warning, 2800);
            return;
        }
        ScopeToast::showToast(this,
                              QStringLiteral("已为 CH%1 生成严苛包络模板 (±0.08 div / ±0.18 div)")
                                  .arg(w->maskTestStats().sourceChannel),
                              ScopeToast::Level::Success, 2800);
    });
    m_maskStopOnFailAct = maskMenu->addAction(QStringLiteral("越界即自动停机 (Stop on Fail)"));
    m_maskStopOnFailAct->setCheckable(true);
    connect(m_maskStopOnFailAct, &QAction::triggered, this, [this](bool on) {
        if (WaveformWidget *w = activePlot())
            w->setMaskStopOnViolation(on);
    });
    maskMenu->addSeparator();
    maskMenu->addAction(QStringLiteral("清零 Pass/Fail 统计计数"), this, [this]() {
        if (WaveformWidget *w = activePlot()) {
            w->resetMaskStats();
            ScopeToast::showToast(this, QStringLiteral("已清零模板越界统计计数"),
                                  ScopeToast::Level::Info, 2000);
        }
    });

    m_generalDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_1));
    m_channelsDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_2));
    m_acqDispDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_3));
    m_mathDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_4));
    m_measureDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_5));
    m_protocolDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_6));
    m_fftDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_7));
    m_eyeDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_9));
    m_cursorDock->toggleViewAction()->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_8));
    m_viewMenu->addSeparator();

    m_layoutMenu = new QMenu(QStringLiteral("工作区布局"), this);
    m_layoutMenu->addAction(QStringLiteral("默认示波布局"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::DefaultScope);
    });
    m_layoutMenu->addAction(QStringLiteral("频谱与电源分析"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::SpectrumPower);
    });
    m_layoutMenu->addAction(QStringLiteral("协议解码调试"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::ProtocolDebug);
    });
    m_layoutMenu->addAction(QStringLiteral("多通道精测与光标"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::PrecisionMeasure);
    });
    m_layoutMenu->addAction(QStringLiteral("高级触发与采集"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::TriggerCapture);
    });
    m_layoutMenu->addAction(QStringLiteral("全景分析工作台"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::FullAnalysis);
    });
    m_layoutMenu->addAction(QStringLiteral("双屏独立悬浮布局"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::DualScreenFloat);
    });
    m_layoutMenu->addSeparator();
    m_layoutMenu->addAction(QStringLiteral("全部停靠回主窗"), this, &MainWindow::dockAllFloatingWindows);
    m_layoutMenu->addAction(QStringLiteral("专注全屏波形 (F11)"), this, &MainWindow::toggleZenMode);
    m_layoutMenu->addSeparator();
    m_layoutMenu->addAction(QStringLiteral("恢复默认布局"), this, &MainWindow::resetDockLayout);

    m_viewMenu->addMenu(m_layoutMenu);
    m_viewMenu->addAction(QStringLiteral("双屏独立悬浮布局"), this, [this]() {
        applyWorkspacePreset(WorkspacePreset::DualScreenFloat);
    });
    m_viewMenu->addAction(QStringLiteral("全部停靠回主窗"), this, &MainWindow::dockAllFloatingWindows);
    auto *zenAct = m_viewMenu->addAction(QStringLiteral("专注全屏波形"), this, &MainWindow::toggleZenMode, Qt::Key_F11);
    addAction(zenAct);
    addAction(m_generalDock->toggleViewAction());
    m_viewMenu->addAction(QStringLiteral("恢复默认布局"), this, &MainWindow::resetDockLayout);
    m_viewMenu->addSeparator();
    m_viewMenu->addAction(QStringLiteral("返回实时采集"), this,
                          [this]() { m_stack->setCurrentWidget(m_livePage); });
    QMenu *splitMenu = m_viewMenu->addMenu(QStringLiteral("分屏模式"));
    splitMenu->addAction(QStringLiteral("单屏"),     this, [this](){ changeSplitMode(PlotArea::Single); });
    splitMenu->addAction(QStringLiteral("左右双屏"), this, [this](){ changeSplitMode(PlotArea::Horizontal); });
    splitMenu->addAction(QStringLiteral("上下双屏"), this, [this](){ changeSplitMode(PlotArea::Vertical); });
    splitMenu->addAction(QStringLiteral("上下三屏"), this, [this](){ changeSplitMode(PlotArea::TripleVertical); });
    splitMenu->addAction(QStringLiteral("四宫格"),   this, [this](){ changeSplitMode(PlotArea::Quad); });

    if (isLocalEdition() && !supportsAccessModeSwitch()) {
        QMenu *devMenu = m_inlineMenuBar->addMenu(QStringLiteral("设备"));
        if (m_timeZoneMenu) devMenu->addMenu(m_timeZoneMenu);
        QAction *dirAction = devMenu->addAction(QStringLiteral("本地存储目录..."));
        connect(dirAction, &QAction::triggered, this, &MainWindow::pickLocalStorageDirectory);
        devMenu->addAction(QStringLiteral("本地磁盘容量..."), this, &MainWindow::showDeviceStorageDialog);
        devMenu->addSeparator();
        devMenu->addAction(QStringLiteral("重新扫描本地板卡"), this, &MainWindow::onConnectBtnClicked);
    } else {
        QMenu *netMenu = m_inlineMenuBar->addMenu(supportsAccessModeSwitch()
            ? QStringLiteral("设备") : QStringLiteral("网络"));
        if (supportsAccessModeSwitch()) {
            QMenu *modeSub = netMenu->addMenu(QStringLiteral("接入模式"));
            auto *modeGrp = new QActionGroup(modeSub);
            modeGrp->setExclusive(true);
            m_modeNetworkAct = modeSub->addAction(QStringLiteral("远程下位机 (TCP/IP)"));
            m_modeNetworkAct->setCheckable(true);
            m_modeLocalAct = modeSub->addAction(QStringLiteral("本机 PCIe 采集卡直连 (WD7104/WD6522)"));
            m_modeLocalAct->setCheckable(true);
            modeGrp->addAction(m_modeNetworkAct);
            modeGrp->addAction(m_modeLocalAct);
            connect(m_modeNetworkAct, &QAction::triggered, this, [this]() { switchDeviceAccessMode(false); });
            connect(m_modeLocalAct, &QAction::triggered, this, [this]() { switchDeviceAccessMode(true); });
            netMenu->addSeparator();
        }
        m_timeSyncMenuAct = netMenu->addAction(QStringLiteral("立即对时 (时间同步)"), this, &MainWindow::triggerTimeSyncNow);
        if (m_timeZoneMenu) netMenu->addMenu(m_timeZoneMenu);
        m_netSettingMenuAct = netMenu->addAction(QStringLiteral("连接与共享设置..."));
        connect(m_netSettingMenuAct, &QAction::triggered, this, &MainWindow::onNetworkSettingsClicked);
        m_localDirMenuAct = netMenu->addAction(QStringLiteral("本地存储目录..."), this, &MainWindow::pickLocalStorageDirectory);
        m_rescanLocalMenuAct = netMenu->addAction(QStringLiteral("重新扫描本地板卡"), this, &MainWindow::onConnectBtnClicked);
        m_storageMenuAct = netMenu->addAction(QStringLiteral("下位机状态与容量..."), this, &MainWindow::showDeviceStorageDialog);
        netMenu->addSeparator();
        m_restartServiceAct = netMenu->addAction(QStringLiteral("重启下位机采集服务..."), this, [this]() {
            requestHostControl(FRAME_HOST_CONTROL_RESTART_SERVICE, false);
        });
        m_restartServiceAct->setEnabled(false);
        m_forceRebootAct = netMenu->addAction(QStringLiteral("强制重启下位机（整机）..."), this, [this]() {
            requestHostControl(FRAME_HOST_CONTROL_FORCE_REBOOT, false);
        });
        m_forceRebootAct->setEnabled(false);
        netMenu->addSeparator();
        m_resumeReadMenuAct = netMenu->addAction(QStringLiteral("继续读取设备记录"), m_acqController,
                                                 &AcquisitionController::resumeShareReading);
        if (supportsAccessModeSwitch())
            syncAccessModeUi();
    }

    QMenu *helpMenu = m_inlineMenuBar->addMenu(QStringLiteral("帮助"));
    helpMenu->addAction(QStringLiteral("关于"), this, [this]() {
        QDialog dialog(this);
        dialog.setObjectName(QStringLiteral("aboutScopeDialog"));
        dialog.setWindowTitle(QStringLiteral("关于 加固型分布式存储示波器"));
        dialog.setMinimumWidth(420);
        dialog.setStyleSheet(QStringLiteral(
            "QDialog#aboutScopeDialog { background:#0B1019; }"
            "QFrame#aboutHeaderCard { background:qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #162233, stop:1 #101927);"
            "  border:1px solid #2C415A; border-radius:3px; }"
            "QFrame#aboutSpecCard { background:#0F1724; border:1px solid #26384F; border-radius:3px; }"));
        auto *layout = new QVBoxLayout(&dialog);
        layout->setContentsMargins(16, 16, 16, 14);
        layout->setSpacing(12);

        auto *headerCard = new QFrame(&dialog);
        headerCard->setObjectName(QStringLiteral("aboutHeaderCard"));
        auto *header = new QHBoxLayout(headerCard);
        header->setContentsMargins(14, 12, 14, 12);
        header->setSpacing(14);
        auto *logo = new QLabel(headerCard);
        logo->setObjectName(QStringLiteral("companyLogo"));
        logo->setAccessibleName(QStringLiteral("云索科技标志"));
        QPixmap aboutLogoPm(QStringLiteral(":/ui/yunsuo_logo_dark.png"));
        if (aboutLogoPm.isNull()) aboutLogoPm.load(QStringLiteral(":/ui/yunsuo-logo.bmp"));
        aboutLogoPm = aboutLogoPm.scaled(128, 128, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        aboutLogoPm.setDevicePixelRatio(2.0);
        logo->setPixmap(aboutLogoPm);
        logo->setStyleSheet(QStringLiteral("background:transparent;"));
        header->addWidget(logo);

        auto *identity = new QVBoxLayout;
        identity->setSpacing(4);
        auto *name = new QLabel(QStringLiteral("加固型分布式存储示波器"), headerCard);
        name->setStyleSheet(QStringLiteral("font-size:16px; font-weight:bold; color:#EEF8FF; background:transparent;"));
        identity->addWidget(name);
        auto *sub = new QLabel(QStringLiteral("云索科技 · 多通道数据采集与分析软件"), headerCard);
        sub->setStyleSheet(QStringLiteral("font-size:12px; color:#7ECBE8; background:transparent;"));
        identity->addWidget(sub);
        header->addLayout(identity, 1);
        layout->addWidget(headerCard);

        auto *specCard = new QFrame(&dialog);
        specCard->setObjectName(QStringLiteral("aboutSpecCard"));
        auto *details = new QFormLayout(specCard);
        details->setContentsMargins(14, 10, 14, 10);
        details->setHorizontalSpacing(16);
        details->setVerticalSpacing(7);
        auto addSpecRow = [&](const QString &k, const QString &v) {
            auto *kl = new QLabel(k, specCard);
            kl->setStyleSheet(QStringLiteral("color:#89A3BC; font-weight:bold; background:transparent;"));
            auto *vl = new QLabel(v, specCard);
            vl->setStyleSheet(QStringLiteral("color:#DDEAF7; background:transparent;"));
            details->addRow(kl, vl);
        };
        addSpecRow(QStringLiteral("版本"), QStringLiteral("1.0"));
        addSpecRow(QStringLiteral("功能"), QStringLiteral("实时示波、存储与回放、自动测量\n数学运算、FFT / 电源品质、光标及协议解码"));
        addSpecRow(QStringLiteral("采集通道"), QStringLiteral("32 路低速 / 4 路高速模拟输入，16 位分辨率"));
        addSpecRow(QStringLiteral("采样率"), QStringLiteral("低速最高 1 MS/s · 高速最高 125 MS/s"));
        addSpecRow(QStringLiteral("输入量程"), QStringLiteral("多档可调，最大 ±40 V（高速模式支持 50Ω / 1MΩ）"));
        layout->addWidget(specCard);

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        auto *closeBtn = buttons->button(QDialogButtonBox::Close);
        closeBtn->setText(QStringLiteral("关闭"));
        closeBtn->setMinimumWidth(78);
        closeBtn->setFixedHeight(27);
        closeBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#18273B; color:#E4F2FF; border:1px solid #355273; border-radius:3px; font-weight:bold; }"
            "QPushButton:hover { background:#1F3550; border-color:#4DBAE8; color:#FFFFFF; }"));
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        dialog.exec();
    });

    setupTopConsoleCornerBar();
}

void MainWindow::setupTopConsoleCornerBar()
{
    // 顶部操控栏控制按钮已整合到命令栏 / 参数条，保留隐藏兼容对象供访问器与浮窗同步
    m_topCornerWrap = new QWidget(this);
    m_topCornerWrap->setObjectName(QStringLiteral("topConsoleCornerBar"));
    m_topCornerWrap->hide();

    m_cornerStatusLbl = new QLabel(QStringLiteral("STOP"), m_topCornerWrap);
    m_cornerStatusLbl->setObjectName(QStringLiteral("cornerAcqStatusBadge"));
    m_cornerStatusLbl->hide();

    m_consoleCollapseBtn = new QPushButton(QStringLiteral("收起顶栏"), m_topCornerWrap);
    m_consoleCollapseBtn->setObjectName(QStringLiteral("topConsoleCollapseBtn"));
    connect(m_consoleCollapseBtn, &QPushButton::clicked, this, [this]() {
        if (!m_generalDock) return;
        if (m_generalDock->isVisible()) m_generalDock->hide();
        else { m_generalDock->show(); m_generalDock->raise(); syncTopConsoleGeometry(); }
        syncTopConsoleCornerUi();
    });

    m_consoleFloatBtn = new QPushButton(QStringLiteral("浮动顶栏"), m_topCornerWrap);
    m_consoleFloatBtn->setObjectName(QStringLiteral("topConsoleFloatBtn"));
    connect(m_consoleFloatBtn, &QPushButton::clicked, this, &MainWindow::toggleTopConsoleFloating);
}

void MainWindow::addCursorMenu(QMenu *parent)
{
    auto *cursorMenu = parent->addMenu(QStringLiteral("光标"));
    cursorMenu->menuAction()->setCheckable(true);
    QAction *toggle = m_cursorDock->toggleViewAction();
    toggle->setText(QStringLiteral("显示光标面板"));
    cursorMenu->addAction(toggle);
    cursorMenu->addSeparator();

    auto *modes = new QActionGroup(cursorMenu);
    const QString cursorLabels[] = {QStringLiteral("X 轴"),
                                    QStringLiteral("Y 轴"), QStringLiteral("XY"),
                                    QStringLiteral("波形跟踪")};
    const WaveformWidget::CursorMode cursorModes[] = {
        WaveformWidget::CursorX, WaveformWidget::CursorY,
        WaveformWidget::CursorAll, WaveformWidget::CursorTrack
    };
    for (int i = 0; i < 4; ++i) {
        const auto mode = cursorModes[i];
        auto *action = cursorMenu->addAction(cursorLabels[i]);
        action->setCheckable(true);
        modes->addAction(action);
        connect(cursorMenu, &QMenu::aboutToShow, action, [this, action, mode]() {
            action->setChecked(!m_cursorDock->isHidden() && activePlot() && activePlot()->cursorMode() == mode);
        });
        connect(action, &QAction::triggered, this, [this, mode]() {
            setCursorMode(mode);
            m_cursorDock->show();
            m_cursorDock->raise();
        });
    }
    connect(parent, &QMenu::aboutToShow, cursorMenu, [this, cursorMenu]() {
        cursorMenu->menuAction()->setChecked(!m_cursorDock->isHidden());
    });
}

void MainWindow::addProtocolMenu(QMenu *parent)
{
    auto *menu = parent->addMenu(QStringLiteral("协议解码"));
    menu->menuAction()->setCheckable(true);
    m_protocolAct->setText(QStringLiteral("显示协议面板"));
    menu->addAction(m_protocolAct);
    menu->addSeparator();
    connect(parent, &QMenu::aboutToShow, menu, [this, menu]() {
        menu->menuAction()->setChecked(!m_protocolDock->isHidden());
    });

    const struct { DecodeBus bus; const char *label; } choices[] = {
        {DecodeBus::Serial, "串口"}, {DecodeBus::Arinc429, "429"},
        {DecodeBus::Mil1553, "1553"}, {DecodeBus::Spi, "SPI"},
        {DecodeBus::Can, "CAN"}, {DecodeBus::I2c, "I²C"}
    };
    for (const auto &choice : choices) {
        const DecodeBus bus = choice.bus;
        const QString label = QString::fromUtf8(choice.label);
        QAction *action = menu->addAction(label);
        action->setCheckable(true);
        connect(menu, &QMenu::aboutToShow, action, [this, action, bus]() {
            action->setChecked(!m_protocolDock->isHidden() && m_reservedDecodeBus == bus);
        });
        connect(action, &QAction::triggered, this, [this, bus, label]() {
            selectDecodeBus(bus, label);
        });
    }
}

void MainWindow::setupToolbar()
{
    // Row 1: 合并菜单与主控命令栏（左：品牌徽标+菜单+运行组 | 正中：示波/存储/回放 | 右：分屏/布局/连接胶囊/折叠）
    auto *modeHeader = new CenteredCommandHeader(m_topConsoleBox);
    m_modeHeader = modeHeader;
    modeHeader->setObjectName(QStringLiteral("modeHeader"));
    modeHeader->setAttribute(Qt::WA_StyledBackground, true);
    modeHeader->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    modeHeader->setFixedHeight(44);

    auto *leftGroup = new QWidget(modeHeader);
    leftGroup->setObjectName(QStringLiteral("topLeftGroup"));
    leftGroup->setStyleSheet(QStringLiteral("background:transparent;"));
    auto *leftLayout = new QHBoxLayout(leftGroup);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(4);

    // 完整品牌标志（透明去底红蓝双翼 + 云索科技双行字标）
    auto *brandPod = new QWidget(leftGroup);
    brandPod->setObjectName(QStringLiteral("brandLogoPod"));
    brandPod->setToolTip(QStringLiteral("云索科技 · 加固型分布式存储示波器"));
    auto *brandLay = new QHBoxLayout(brandPod);
    brandLay->setContentsMargins(2, 0, 2, 0);
    brandLay->setSpacing(5);

    auto *brandIcon = new QLabel(brandPod);
    brandIcon->setObjectName(QStringLiteral("brandWingsIcon"));
    QPixmap wingsPm(QStringLiteral(":/ui/yunsuo_wings.png"));
    if (!wingsPm.isNull()) {
        wingsPm = wingsPm.scaled(56, 56, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        wingsPm.setDevicePixelRatio(2.0);
        brandIcon->setPixmap(wingsPm);
    }
    brandIcon->setFixedSize(29, 29);
    brandIcon->setAlignment(Qt::AlignCenter);
    brandIcon->setStyleSheet(QStringLiteral("background:transparent;"));
    brandLay->addWidget(brandIcon, 0, Qt::AlignVCenter);

    auto *brandTextCol = new QVBoxLayout;
    brandTextCol->setContentsMargins(0, 1, 0, 1);
    brandTextCol->setSpacing(0);
    auto *brandCn = new QLabel(QStringLiteral("云索科技"), brandPod);
    brandCn->setStyleSheet(QStringLiteral(
        "color:#F1F5F9; font-family:\"Microsoft YaHei UI\"; font-size:12px; font-weight:700;"
        " letter-spacing:1px; background:transparent;"));
    auto *brandEn = new QLabel(QStringLiteral("YUNSUO TECH"), brandPod);
    brandEn->setStyleSheet(QStringLiteral(
        "color:#67C8F5; font-family:\"Consolas\", \"Segoe UI\", monospace; font-size:8px; font-weight:700;"
        " letter-spacing:0.6px; background:transparent;"));
    brandTextCol->addWidget(brandCn);
    brandTextCol->addWidget(brandEn);
    brandLay->addLayout(brandTextCol);
    leftLayout->addWidget(brandPod, 0, Qt::AlignVCenter);

    if (m_inlineMenuBar) {
        m_inlineMenuBar->setParent(leftGroup);
        m_inlineMenuBar->setFixedHeight(28);
        m_inlineMenuBar->setStyleSheet(QStringLiteral(
            "QMenuBar { background:transparent; border:none; spacing:1px; }"
            "QMenuBar::item { padding:4px 5px; border-radius:4px; color:#9BB2C8; background:transparent; }"
            "QMenuBar::item:selected, QMenuBar::item:pressed { background:#16222F; color:#FFFFFF; }"));
        leftLayout->addWidget(m_inlineMenuBar, 0, Qt::AlignVCenter);
    }

    auto makeVDivider = [](QWidget *parent) {
        auto *line = new QFrame(parent);
        line->setFixedSize(1, 20);
        line->setStyleSheet(QStringLiteral("background:#223347; border:none;"));
        return line;
    };
    leftLayout->addWidget(makeVDivider(leftGroup));

    if (m_quickBar && m_quickBar->mainControlWidget()) {
        m_quickBar->mainControlWidget()->setParent(leftGroup);
        leftLayout->addWidget(m_quickBar->mainControlWidget(), 0, Qt::AlignVCenter);
    }

    auto *modeSelector = new QFrame(modeHeader);
    modeSelector->setObjectName(QStringLiteral("modeSelectorPod"));
    modeSelector->setStyleSheet(QStringLiteral(
        "QFrame#modeSelectorPod { background:#060A11; border:1px solid #2C4058; border-radius:5px; }"));
    auto *modeLayout = new QHBoxLayout(modeSelector);
    modeLayout->setContentsMargins(2, 2, 2, 2);
    modeLayout->setSpacing(0);
    m_scopeModeButton = new QPushButton(QStringLiteral("示波"), modeSelector);
    m_recordingModeButton = new QPushButton(QStringLiteral("存储"), modeSelector);
    m_replayModeButton = new QPushButton(QStringLiteral("回放"), modeSelector);
    m_scopeModeButton->setObjectName(QStringLiteral("scopeMode"));
    m_recordingModeButton->setObjectName(QStringLiteral("storageMode"));
    m_replayModeButton->setObjectName(QStringLiteral("replayMode"));
    auto *modes = new QButtonGroup(modeHeader);
    QPushButton *const modeButtons[] = {m_scopeModeButton, m_recordingModeButton, m_replayModeButton};
    for (int i = 0; i < 3; ++i) {
        auto *button = modeButtons[i];
        button->setCheckable(true);
        button->setFixedHeight(26);
        button->setMinimumWidth(56);
        button->setCursor(Qt::PointingHandCursor);
        button->setStyleSheet(QStringLiteral(
            "QPushButton { background:transparent; color:#8FA6BF; border:none;"
            " border-radius:4px; padding:0px 10px; font-size:12px; }"
            "QPushButton:hover:enabled:!checked { background:#101B29; color:#DCE7F3; }"
            "QPushButton:checked { background:#164E63; color:#FFFFFF; font-weight:600; }"
            "QPushButton:disabled:!checked { color:#526478; }"));
        modes->addButton(button);
        modeLayout->addWidget(button);
    }
    m_scopeModeButton->setChecked(true);

    auto *rightGroup = new QWidget(modeHeader);
    rightGroup->setObjectName(QStringLiteral("topRightGroup"));
    rightGroup->setStyleSheet(QStringLiteral("background:transparent;"));
    auto *rightLayout = new QHBoxLayout(rightGroup);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(6);

    auto *screenControls = new QFrame(rightGroup);
    screenControls->setObjectName(QStringLiteral("workspacePod"));
    screenControls->setStyleSheet(QStringLiteral("QFrame#workspacePod { background:transparent; border:none; }"));
    auto *screenLayout = new QHBoxLayout(screenControls);
    screenLayout->setContentsMargins(0, 0, 0, 0);
    screenLayout->setSpacing(4);

    m_splitCombo = new QComboBox(screenControls);
    m_splitCombo->setObjectName(QStringLiteral("screenLayout"));
    m_splitCombo->setFixedHeight(28);
    m_splitCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_splitCombo->setToolTip(QStringLiteral("分屏模式"));
    m_splitCombo->addItems({QStringLiteral("单屏"), QStringLiteral("左右双屏"),
                            QStringLiteral("上下双屏"), QStringLiteral("上下三屏"),
                            QStringLiteral("四宫格")});
    connect(m_splitCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) { changeSplitMode(static_cast<PlotArea::Mode>(index)); });
    screenLayout->addWidget(m_splitCombo);

    m_screenChannelButton = new QToolButton(screenControls);
    m_screenChannelButton->setObjectName(QStringLiteral("screenChannels"));
    m_screenChannelButton->setText(QStringLiteral("屏1通道"));
    m_screenChannelButton->setFixedHeight(28);
    m_screenChannelButton->setMinimumWidth(64);
    m_screenChannelButton->setPopupMode(QToolButton::InstantPopup);
    setupScreenChannelMenu();
    screenLayout->addWidget(m_screenChannelButton);

    m_scopeCombo = new QComboBox(screenControls);
    m_scopeCombo->setFixedHeight(28);
    m_scopeCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_scopeCombo->addItems({QStringLiteral("当前屏"), QStringLiteral("所有屏"), QStringLiteral("联动时间轴")});
    connect(m_scopeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        onScopeChanged(index == 1);
        if (index != 2) return;
        auto *area = currentPlotArea();
        m_timeLinkedAreas.insert(area);
        if (auto *w = area->activeWidget()) area->applyTimeView(w->timeScaleMs(), w->timeOffsetMs());
        refreshScopeSummary();
    });
    screenLayout->addWidget(m_scopeCombo);

    m_layoutButton = new QToolButton(screenControls);
    m_layoutButton->setObjectName(QStringLiteral("workspaceLayoutButton"));
    m_layoutButton->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Layout, QColor(0x9B, 0xB2, 0xC8), 14));
    m_layoutButton->setIconSize(QSize(14, 14));
    m_layoutButton->setFixedSize(28, 28);
    m_layoutButton->setPopupMode(QToolButton::InstantPopup);
    m_layoutButton->setMenu(m_layoutMenu);
    m_layoutButton->setToolTip(QStringLiteral("切换工作区布局预设 / 恢复默认布局"));
    screenLayout->addWidget(m_layoutButton);

    m_fullscreenBtn = new QToolButton(screenControls);
    m_fullscreenBtn->setObjectName(QStringLiteral("fullscreenToggleBtn"));
    m_fullscreenBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Fullscreen, QColor(0x9B, 0xB2, 0xC8), 14));
    m_fullscreenBtn->setIconSize(QSize(14, 14));
    m_fullscreenBtn->setFixedSize(28, 28);
    m_fullscreenBtn->setToolTip(QStringLiteral("专注全屏波形 (F11)"));
    connect(m_fullscreenBtn, &QToolButton::clicked, this, &MainWindow::toggleZenMode);
    screenLayout->addWidget(m_fullscreenBtn);

    rightLayout->addWidget(screenControls);
    rightLayout->addWidget(makeVDivider(rightGroup));

    auto *connectionPod = new QFrame(rightGroup);
    connectionPod->setObjectName(QStringLiteral("connectionPod"));
    connectionPod->setStyleSheet(QStringLiteral(
        "QFrame#connectionPod { background:#0B121C; border:1px solid #2C4058; border-radius:14px; }"));
    auto *connectionLayout = new QHBoxLayout(connectionPod);
    connectionLayout->setContentsMargins(6, 2, 4, 2);
    connectionLayout->setSpacing(4);

    m_connStatusLabel = new QLabel(connectionPod);
    m_connStatusLabel->setObjectName(QStringLiteral("deviceConnectionStatus"));
    m_connStatusLabel->setFixedHeight(24);
    m_connStatusLabel->setAlignment(Qt::AlignCenter);

    m_connSettingsBtn = new QPushButton(connectionPod);
    m_connSettingsBtn->setObjectName(QStringLiteral("deviceConnectionSettings"));
    m_connSettingsBtn->setFixedHeight(24);
    m_connSettingsBtn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    m_connSettingsBtn->setCursor(Qt::PointingHandCursor);

    m_connButton = new QPushButton(connectionPod);
    m_connButton->setObjectName(QStringLiteral("deviceConnection"));
    m_connButton->setFixedHeight(22);
    m_connButton->setMinimumWidth(42);
    m_connButton->setCursor(Qt::PointingHandCursor);

    connectionLayout->addWidget(m_connStatusLabel);
    connectionLayout->addWidget(m_connSettingsBtn);
    connectionLayout->addWidget(m_connButton);
    connect(m_connButton, &QPushButton::clicked, this, &MainWindow::onConnectBtnClicked);
    connect(m_connSettingsBtn, &QPushButton::clicked, this, &MainWindow::onNetworkSettingsClicked);
    updateConnectionUI(ScopeDeviceBackend::Disconnected);
    rightLayout->addWidget(connectionPod);

    m_paramsCollapseBtn = new QPushButton(rightGroup);
    m_paramsCollapseBtn->setObjectName(QStringLiteral("topParamsCollapseBtn"));
    m_paramsCollapseBtn->setFixedSize(28, 28);
    m_paramsCollapseBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::ChevronUp, QColor(0x9B, 0xB2, 0xC8), 13));
    m_paramsCollapseBtn->setIconSize(QSize(13, 13));
    m_paramsCollapseBtn->setCursor(Qt::PointingHandCursor);
    m_paramsCollapseBtn->setFocusPolicy(Qt::NoFocus);
    m_paramsCollapseBtn->setToolTip(QStringLiteral("收起 / 展开参数条"));
    connect(m_paramsCollapseBtn, &QPushButton::clicked, this, [this]() {
        setTopParamsCollapsed(!m_paramsCollapsed);
    });
    rightLayout->addWidget(m_paramsCollapseBtn);

    modeHeader->setZones(leftGroup, modeSelector, rightGroup);

    modeHeader->setStyleSheet(QStringLiteral(
        "QWidget#modeHeader { background:#09101A; border-bottom:1px solid #1F2E40; }"
        "#modeHeader QPushButton#deviceConnection {"
        "  background:#152538; color:#DCE7F3; border:1px solid #2C4058; border-radius:11px;"
        "  padding:0px 8px; font-size:11px; min-height:20px;"
        "}"
        "#modeHeader QPushButton#deviceConnection:hover:enabled {"
        "  background:#1D3852; border-color:#38BDF8; color:#FFFFFF;"
        "}"
        "#modeHeader QPushButton#deviceConnectionSettings {"
        "  background:transparent; color:#DCE7F3; border:none; padding:0px 4px;"
        "  font-family:\"Consolas\", monospace; font-size:11px; min-height:20px;"
        "}"
        "#modeHeader QPushButton#deviceConnectionSettings:hover:enabled { color:#38BDF8; }"
        "#workspacePod QComboBox { padding:1px 6px; font-size:11px; }"
        "#workspacePod QToolButton {"
        "  background:#101926; color:#C4D3E3; border:1px solid #2C4058; border-radius:5px; padding:0px 4px;"
        "}"
        "#workspacePod QToolButton::menu-indicator { image:none; width:0px; }"
        "#workspacePod QToolButton:hover:enabled { border-color:#38BDF8; color:#FFFFFF; background:#16222F; }"));
    connect(m_scopeModeButton, &QPushButton::clicked, this, [this]() { setRecordingMode(false); });
    connect(m_recordingModeButton, &QPushButton::clicked, this, [this]() { setRecordingMode(true); });
    connect(m_replayModeButton, &QPushButton::clicked, this, &MainWindow::enterReplayBrowserMode);
    if (auto *topLay = qobject_cast<QVBoxLayout *>(m_topConsoleBox->layout()))
        topLay->insertWidget(0, modeHeader);

    // Row 2: 模式感知参数条（38px，含 1px 底边 + 上下各 5px 留白，全部控件严格统一 26px 高度并水平对齐）
    auto *sessionStrip = new QWidget(m_paramsCollapseBox);
    m_sessionStrip = sessionStrip;
    sessionStrip->setObjectName(QStringLiteral("sessionStrip"));
    sessionStrip->setAttribute(Qt::WA_StyledBackground, true);
    sessionStrip->setStyleSheet(QStringLiteral(
        "QWidget#sessionStrip { background:#0B121C; border-bottom:1px solid #1F2E40; }"
        "QWidget#sessionStrip QComboBox, QWidget#sessionStrip QDoubleSpinBox {"
        " min-height:24px; max-height:24px; padding-top:0px; padding-bottom:0px; }"
        "QWidget#sessionStrip QPushButton {"
        " min-height:24px; max-height:24px; padding-top:0px; padding-bottom:0px; }"
        "QWidget#sessionStrip QFrame#boardSwitchPod QPushButton {"
        " min-height:20px; max-height:20px; padding-top:0px; padding-bottom:0px; }"));
    sessionStrip->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    sessionStrip->setFixedHeight(37);
    auto *stripLay = new QHBoxLayout(sessionStrip);
    m_sessionStripLay = stripLay;
    stripLay->setContentsMargins(10, 5, 10, 5);
    stripLay->setSpacing(10);

    constexpr int kRow2H = 26;
    const QString barKeyLblCss = QStringLiteral("color:#8AA2BA; font-size:11px; background:transparent;");
    auto makeBarKeyLabel = [&](const QString &text, QWidget *parent) {
        auto *lbl = new QLabel(text, parent);
        lbl->setStyleSheet(barKeyLblCss);
        lbl->setFixedHeight(kRow2H);
        lbl->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
        return lbl;
    };

    // 实时会话容器
    m_liveSessionPod = new QWidget(sessionStrip);
    m_liveSessionPod->setFixedHeight(kRow2H);
    auto *liveLay = new QHBoxLayout(m_liveSessionPod);
    liveLay->setContentsMargins(0, 0, 0, 0);
    liveLay->setSpacing(8);

    auto *boardSwitchPod = new QFrame(m_liveSessionPod);
    m_boardSwitchPod = boardSwitchPod;
    boardSwitchPod->setObjectName(QStringLiteral("boardSwitchPod"));
    boardSwitchPod->setFixedHeight(kRow2H);
    boardSwitchPod->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    boardSwitchPod->setStyleSheet(QStringLiteral(
        "QFrame#boardSwitchPod { background:#121C2B; border:1px solid #263950; border-radius:4px; }"));
    auto *boardLay = new QHBoxLayout(boardSwitchPod);
    boardLay->setContentsMargins(1, 1, 1, 1);
    boardLay->setSpacing(0);
    m_board6522Btn = new QPushButton(QStringLiteral("低速 · 32路"), boardSwitchPod);
    m_board7104Btn = new QPushButton(QStringLiteral("高速 · 4路"), boardSwitchPod);
    m_board6522Btn->setObjectName(QStringLiteral("boardMode6522"));
    m_board7104Btn->setObjectName(QStringLiteral("boardMode7104"));
    QPushButton *const boardBtns[] = {m_board6522Btn, m_board7104Btn};
    const uint16_t boardIds[] = {FRAME_BOARD_ID_WD6522, FRAME_BOARD_ID_WD7104};
    for (int i = 0; i < 2; ++i) {
        auto *btn = boardBtns[i];
        btn->setCheckable(true);
        btn->setFixedHeight(kRow2H - 4);
        btn->setMinimumWidth(btn->fontMetrics().horizontalAdvance(btn->text()) + 26);
        btn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        btn->setCursor(Qt::PointingHandCursor);
        const QString rad = (i == 0)
            ? QStringLiteral("border-top-left-radius:3px; border-bottom-left-radius:3px; border-right:none;")
            : QStringLiteral("border-top-right-radius:3px; border-bottom-right-radius:3px;");
        btn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#141C28; color:#9EB2C7; border:1px solid #35475E; padding:0px 6px; font-size:11px; min-height:20px; max-height:20px; %1 }"
            "QPushButton:hover:enabled:!checked { border-color:#39A5C8; color:#EAF6FC; background:#19283B; }"
            "QPushButton:checked { background:#174764; border-color:#39C6E8; color:#FFFFFF; font-weight:bold; }"
            "QPushButton:disabled:!checked { color:#556578; border-color:#222E3D; background:#101620; }").arg(rad));
        boardLay->addWidget(btn, 0, Qt::AlignVCenter);
        const uint16_t targetId = boardIds[i];
        connect(btn, &QPushButton::clicked, this, [this, targetId]() { requestBoardSwitch(targetId); });
    }
    boardSwitchPod->hide();
    liveLay->addWidget(boardSwitchPod, 0, Qt::AlignVCenter);

    auto *hwSpecPod = new QFrame(m_liveSessionPod);
    hwSpecPod->setObjectName(QStringLiteral("hwSpecPod"));
    hwSpecPod->setFixedHeight(kRow2H);
    hwSpecPod->setStyleSheet(QStringLiteral("QFrame#hwSpecPod { background:transparent; border:none; }"));
    auto *hwLay = new QHBoxLayout(hwSpecPod);
    hwLay->setContentsMargins(0, 0, 0, 0);
    hwLay->setSpacing(10);

    m_storageOptionsWidget = new QWidget(hwSpecPod);
    m_storageOptionsWidget->setFixedHeight(kRow2H);
    auto *storageLayout = new QHBoxLayout(m_storageOptionsWidget);
    storageLayout->setContentsMargins(0, 0, 2, 0);
    storageLayout->setSpacing(5);
    storageLayout->addWidget(makeBarKeyLabel(QStringLiteral("方式"), m_storageOptionsWidget), 0, Qt::AlignVCenter);
    auto *stSegWrap = new QWidget(m_storageOptionsWidget);
    stSegWrap->setFixedHeight(kRow2H);
    auto *stSegLay = new QHBoxLayout(stSegWrap);
    stSegLay->setContentsMargins(0, 0, 0, 0);
    stSegLay->setSpacing(0);
    auto *stGroup = new QButtonGroup(stSegWrap);
    m_storageContBtn = new QPushButton(QStringLiteral("连续采集"), stSegWrap);
    m_storageTrigBtn = new QPushButton(QStringLiteral("触发采集"), stSegWrap);
    m_storageContBtn->setObjectName(QStringLiteral("storageAcqContinuous"));
    m_storageTrigBtn->setObjectName(QStringLiteral("storageAcqTriggered"));
    QPushButton *const stBtns[] = {m_storageContBtn, m_storageTrigBtn};
    for (int i = 0; i < 2; ++i) {
        auto *btn = stBtns[i];
        btn->setCheckable(true);
        btn->setFixedHeight(kRow2H);
        const QString rad = (i == 0)
            ? QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px; border-right:none;")
            : QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px;");
        btn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#141C28; color:#9EB2C7; border:1px solid #35475E; padding:0px 9px; font-size:11px; min-height:24px; max-height:24px; %1 }"
            "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
            "QPushButton:checked { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }"
            "QPushButton:disabled:!checked { color:#5E6D80; border-color:#232F3F; background:#101620; }").arg(rad));
        stGroup->addButton(btn, i);
        stSegLay->addWidget(btn, 0, Qt::AlignVCenter);
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            m_storageAcqIndex = i;
            updateAcquisitionControls();
            updateCaptureTiming();
        });
    }
    m_storageContBtn->setChecked(true);
    storageLayout->addWidget(stSegWrap, 0, Qt::AlignVCenter);
    hwLay->addWidget(m_storageOptionsWidget, 0, Qt::AlignVCenter);

    m_sampleRateWidget = new QWidget(hwSpecPod);
    m_sampleRateWidget->setFixedHeight(kRow2H);
    auto *srLayout = new QHBoxLayout(m_sampleRateWidget);
    srLayout->setContentsMargins(0, 0, 0, 0);
    srLayout->setSpacing(5);
    srLayout->addWidget(makeBarKeyLabel(QStringLiteral("采样率"), m_sampleRateWidget), 0, Qt::AlignVCenter);
    m_sampleRateCombo = new QComboBox(m_sampleRateWidget);
    m_sampleRateCombo->setObjectName(QStringLiteral("sampleRateCombo"));
    m_sampleRateCombo->setFixedHeight(kRow2H);
    m_sampleRateCombo->setMinimumWidth(74);
    resetSampleRateComboToDefault();
    connect(m_sampleRateCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateCaptureTiming();
        if (m_storageController && m_storageController->lastStorageInfo().valid)
            updateStorageUi();
        if (m_protocolDockWidget && m_protocolController &&
            (!m_stack || m_stack->currentWidget() == m_livePage)) {
            const double sr = selectedSampleRateHz();
            if (sr > 0.0) {
                const ProtocolBusKind bus = m_protocolController->activeBus();
                if (bus == ProtocolBusKind::Serial)
                    m_protocolDockWidget->setSerialOversampleInfo(sr, m_protocolController->config().baudRate);
                else if (isGenericBusKind(bus))
                    m_protocolDockWidget->setBusOversampleInfo(bus, sr);
            }
        }
        statusBar()->showMessage(QStringLiteral("采样率设置为 %1，下一次启动采集时生效")
                                     .arg(m_sampleRateCombo->currentText()), 3000);
    });
    srLayout->addWidget(m_sampleRateCombo, 0, Qt::AlignVCenter);
    hwLay->addWidget(m_sampleRateWidget, 0, Qt::AlignVCenter);

    m_finiteOptionsWidget = new QWidget(hwSpecPod);
    m_finiteOptionsWidget->setFixedHeight(kRow2H);
    auto *timingLayout = new QHBoxLayout(m_finiteOptionsWidget);
    timingLayout->setContentsMargins(0, 0, 0, 0);
    timingLayout->setSpacing(10);

    m_memDepthWrap = new QWidget(m_finiteOptionsWidget);
    m_memDepthWrap->setFixedHeight(kRow2H);
    auto *memLay = new QHBoxLayout(m_memDepthWrap);
    memLay->setContentsMargins(0, 0, 0, 0);
    memLay->setSpacing(5);
    memLay->addWidget(makeBarKeyLabel(QStringLiteral("存储深度"), m_memDepthWrap), 0, Qt::AlignVCenter);
    m_memDepthCombo = new QComboBox(m_memDepthWrap);
    m_memDepthCombo->setObjectName(QStringLiteral("scopeMemDepthCombo"));
    m_memDepthCombo->setFixedHeight(kRow2H);
    m_memDepthCombo->setMinimumWidth(88);
    static const struct { const char *label; int units; } kMemDepths[] = {
        {"自动", 0}, {"流畅自动 (≤2M)", -2048}, {"64K", 64}, {"256K", 256}, {"512K", 512},
        {"1M", 1024}, {"2M", 2048}, {"4M", 4096}, {"8M", 8192}, {"16M", 16384}
    };
    for (const auto &entry : kMemDepths)
        m_memDepthCombo->addItem(QString::fromUtf8(entry.label), entry.units);
    m_memDepthCombo->setCurrentIndex(0);
    m_memDepthCombo->setToolTip(QStringLiteral(
        "自动：按水平时基自动决定采样点数；\n"
        "流畅自动 (≤2M)：连续示波刷新上限 2M 点/路以保持高帧率，点「单次」仍按满深度抓全量细节；\n"
        "固定深度（64K~16M）：严格锁定每轮采样点数为该深度（上下限一致），超限时自动锚定在触发点 T0。"));
    connect(m_memDepthCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateCaptureTiming();
        if (canLiveReconfigure() && m_finiteAcquisition && !m_recordingMode)
            scheduleLiveReconfigure();
    });
    memLay->addWidget(m_memDepthCombo, 0, Qt::AlignVCenter);

    auto *trigPosLbl = makeBarKeyLabel(QStringLiteral("触发位置"), m_memDepthWrap);
    trigPosLbl->setContentsMargins(4, 0, 0, 0);
    memLay->addWidget(trigPosLbl, 0, Qt::AlignVCenter);
    m_trigPosCombo = new QComboBox(m_memDepthWrap);
    m_trigPosCombo->setObjectName(QStringLiteral("scopeTrigPosCombo"));
    m_trigPosCombo->setFixedHeight(kRow2H);
    m_trigPosCombo->setMinimumWidth(84);
    m_trigPosCombo->addItem(QStringLiteral("靠左 10%"), 10);
    m_trigPosCombo->addItem(QStringLiteral("居中 50%"), 50);
    m_trigPosCombo->addItem(QStringLiteral("靠右 90%"), 90);
    m_trigPosCombo->setCurrentIndex(1);
    m_trigPosCombo->setToolTip(QStringLiteral(
        "水平触发参考位置 (Horizontal Reference)：\n"
        "• 靠左 10%：留 10% 预触发、90% 采触发后数据（推荐用于串口/总线长报文抓包）\n"
        "• 居中 50%：前后各 50% 对称观察（通用周期波/边沿调试默认）\n"
        "• 靠右 90%：留 90% 预触发历史，回看故障/复位发生前的根因波形"));
    connect(m_trigPosCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        syncTriggerReferenceToPlots(true);
        int keepLen = 0, keepOff = 0;
        if (canLiveReconfigure() && m_finiteAcquisition && !m_recordingMode &&
            !activeHardwareCoversScopeView(keepLen, keepOff)) {
            scheduleLiveReconfigure();
        }
    });
    memLay->addWidget(m_trigPosCombo, 0, Qt::AlignVCenter);
    timingLayout->addWidget(m_memDepthWrap, 0, Qt::AlignVCenter);

    m_manualTimingWrap = new QWidget(m_finiteOptionsWidget);
    m_manualTimingWrap->setFixedHeight(kRow2H);
    auto *manualLayout = new QHBoxLayout(m_manualTimingWrap);
    manualLayout->setContentsMargins(0, 0, 0, 0);
    manualLayout->setSpacing(5);

    m_captureDuration = new ManualTimingSpinBox(m_manualTimingWrap);
    m_captureDuration->setObjectName(QStringLiteral("captureDuration"));
    m_captureDuration->setFixedHeight(kRow2H);
    m_captureDuration->setDecimals(3);
    m_captureDuration->setRange(0.001, 209715.2);
    m_captureDuration->setValue(10.0);
    m_captureDuration->setSuffix(QStringLiteral(" ms"));
    m_captureDuration->setMinimumWidth(104);
    m_captureDuration->setSingleStep(1.0);
    connect(m_captureDuration, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        updateCaptureTiming();
        scheduleLiveReconfigure();
    });
    connect(m_captureDuration, &QAbstractSpinBox::editingFinished, this, [this]() {
        updateCaptureTiming();
    });
    manualLayout->addWidget(makeBarKeyLabel(QStringLiteral("每轮时长"), m_manualTimingWrap), 0, Qt::AlignVCenter);
    manualLayout->addWidget(m_captureDuration, 0, Qt::AlignVCenter);

    m_triggerOffset = new ManualTimingSpinBox(m_manualTimingWrap);
    m_triggerOffset->setObjectName(QStringLiteral("triggerOffset"));
    m_triggerOffset->setFixedHeight(kRow2H);
    m_triggerOffset->setDecimals(3);
    m_triggerOffset->setRange(-209715.2, 209715.2);
    m_triggerOffset->setValue(0.0);
    m_triggerOffset->setSuffix(QStringLiteral(" ms"));
    m_triggerOffset->setMinimumWidth(104);
    m_triggerOffset->setSingleStep(0.5);
    connect(m_triggerOffset, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        updateCaptureTiming();
        scheduleLiveReconfigure();
    });
    connect(m_triggerOffset, &QAbstractSpinBox::editingFinished, this, [this]() {
        updateCaptureTiming();
    });
    auto *trigOffLbl = makeBarKeyLabel(QStringLiteral("触发偏移"), m_manualTimingWrap);
    trigOffLbl->setContentsMargins(4, 0, 0, 0);
    manualLayout->addWidget(trigOffLbl, 0, Qt::AlignVCenter);
    manualLayout->addWidget(m_triggerOffset, 0, Qt::AlignVCenter);
    timingLayout->addWidget(m_manualTimingWrap, 0, Qt::AlignVCenter);

    hwLay->addWidget(m_finiteOptionsWidget, 0, Qt::AlignVCenter);
    liveLay->addWidget(hwSpecPod, 0, Qt::AlignVCenter);
    stripLay->addWidget(m_liveSessionPod, 0, Qt::AlignVCenter);

    // 回放会话左侧容器（数据源切换统一在左侧面板，此处保留返回实时与连续性检测）
    m_replaySessionPod = new QWidget(sessionStrip);
    m_replaySessionPod->setFixedHeight(kRow2H);
    auto *repBarLay = new QHBoxLayout(m_replaySessionPod);
    repBarLay->setContentsMargins(0, 0, 0, 0);
    repBarLay->setSpacing(6);
    const QString repBtnCss = QStringLiteral(
        "QPushButton { background:#101926; color:#DCE7F3; border:1px solid #2C4058;"
        " border-radius:4px; padding:0px 10px; font-size:11px; min-height:24px; max-height:24px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#FFFFFF; background:#16222F; }");
    auto makeRepBtn = [&](const QString &txt, const QString &accentCss = QString()) {
        auto *b = new QPushButton(txt, m_replaySessionPod);
        b->setFixedHeight(kRow2H);
        b->setCursor(Qt::PointingHandCursor);
        b->setStyleSheet(accentCss.isEmpty() ? repBtnCss : accentCss);
        repBarLay->addWidget(b, 0, Qt::AlignVCenter);
        return b;
    };
    m_replayBackAct = new QAction(QStringLiteral("◀ 返回实时采集"), this);
    connect(m_replayBackAct, &QAction::triggered, this, [this]() { m_stack->setCurrentWidget(m_livePage); });
    auto *repBackBtn = makeRepBtn(
        QStringLiteral("◀ 返回实时采集"),
        QStringLiteral("QPushButton { background:#164E63; color:#FFFFFF; border:1px solid #38BDF8;"
                       " border-radius:4px; padding:0px 12px; font-size:11px; font-weight:600; min-height:24px; max-height:24px; }"
                       "QPushButton:hover { border-color:#7DD3FC; background:#1C627C; }"));
    connect(repBackBtn, &QPushButton::clicked, m_replayBackAct, &QAction::trigger);
    auto *repContBtn = makeRepBtn(QStringLiteral("波形连续性检测..."));
    connect(repContBtn, &QPushButton::clicked, this, &MainWindow::openContinuityCheckDialog);
    m_replaySessionPod->hide();
    stripLay->addWidget(m_replaySessionPod, 0, Qt::AlignVCenter);

    // 居中弹簧 + 通用视图控制组（示波 / 存储 / 回放统一居中偏左：显示设置标签 + 叠加|共轴 + Zoom + ▼T0）
    stripLay->addStretch(2);

    auto *centerViewPod = new QWidget(sessionStrip);
    centerViewPod->setFixedHeight(kRow2H);
    auto *centerViewLay = new QHBoxLayout(centerViewPod);
    centerViewLay->setContentsMargins(0, 0, 0, 0);
    centerViewLay->setSpacing(6);

    auto *dispSettingLbl = makeBarKeyLabel(QStringLiteral("显示设置"), centerViewPod);
    dispSettingLbl->setObjectName(QStringLiteral("sessionDisplaySettingsLabel"));
    centerViewLay->addWidget(dispSettingLbl, 0, Qt::AlignVCenter);

    auto *vertSeg = new QWidget(centerViewPod);
    vertSeg->setFixedHeight(kRow2H);
    auto *vertSegLay = new QHBoxLayout(vertSeg);
    vertSegLay->setContentsMargins(0, 0, 0, 0);
    vertSegLay->setSpacing(0);
    auto *vertSegGrp = new QButtonGroup(vertSeg);
    m_vertStackedBtn = new QPushButton(QStringLiteral("叠加"), vertSeg);
    m_vertStackedBtn->setObjectName(QStringLiteral("sessionVertStackedBtn"));
    m_vertStackedBtn->setCheckable(true);
    m_vertStackedBtn->setChecked(true);
    m_vertStackedBtn->setFixedHeight(kRow2H);
    m_vertStackedBtn->setCursor(Qt::PointingHandCursor);
    m_vertStackedBtn->setToolTip(QStringLiteral("叠加模式：各通道独立垂直档位和零位，可自由错开观察"));
    m_vertStackedBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#101926; color:#8FA6BF; border:1px solid #2A3D55; border-right:none;"
        " border-top-left-radius:4px; border-bottom-left-radius:4px; padding:0px 10px; font-size:11px; min-height:24px; max-height:24px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#EAF6FC; }"
        "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; font-weight:600; }"));

    m_vertCoaxBtn = new QPushButton(QStringLiteral("共轴"), vertSeg);
    m_vertCoaxBtn->setObjectName(QStringLiteral("sessionVertCoaxBtn"));
    m_vertCoaxBtn->setCheckable(true);
    m_vertCoaxBtn->setFixedHeight(kRow2H);
    m_vertCoaxBtn->setCursor(Qt::PointingHandCursor);
    m_vertCoaxBtn->setToolTip(QStringLiteral("共轴模式：全屏通道共用同一垂直刻度和零位，便于同轴对比幅值"));
    m_vertCoaxBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#101926; color:#8FA6BF; border:1px solid #2A3D55;"
        " border-top-right-radius:4px; border-bottom-right-radius:4px; padding:0px 10px; font-size:11px; min-height:24px; max-height:24px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#EAF6FC; }"
        "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; font-weight:600; }"));

    vertSegGrp->addButton(m_vertStackedBtn, 1);
    vertSegGrp->addButton(m_vertCoaxBtn, 0);
    vertSegLay->addWidget(m_vertStackedBtn, 0, Qt::AlignVCenter);
    vertSegLay->addWidget(m_vertCoaxBtn, 0, Qt::AlignVCenter);
    auto applyPerChannelMode = [this](bool perCh) {
        PlotArea *area = currentPlotArea();
        if (!area) return;
        for (auto *w : area->widgets())
            if (w) w->setPerChannelVertical(perCh);
        if (area == m_plotArea && m_channelSidebar)
            m_channelSidebar->setPerChannelVerticalEnabled(perCh);
        refreshFocusVerticalUi();
    };
    connect(m_vertStackedBtn, &QPushButton::clicked, this, [applyPerChannelMode]() { applyPerChannelMode(true); });
    connect(m_vertCoaxBtn, &QPushButton::clicked, this, [applyPerChannelMode]() { applyPerChannelMode(false); });
    centerViewLay->addWidget(vertSeg, 0, Qt::AlignVCenter);

    m_sessionZoomBtn = new QPushButton(QStringLiteral("Zoom"), centerViewPod);
    m_sessionZoomBtn->setObjectName(QStringLiteral("sessionZoomBtn"));
    m_sessionZoomBtn->setCheckable(true);
    m_sessionZoomBtn->setFixedHeight(kRow2H);
    m_sessionZoomBtn->setCursor(Qt::PointingHandCursor);
    m_sessionZoomBtn->setToolTip(QStringLiteral("开启/关闭双视窗局部放大"));
    m_sessionZoomBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#101926; color:#8FA6BF; border:1px solid #2A3D55;"
        " border-radius:4px; padding:0px 10px; font-size:11px; min-height:24px; max-height:24px;"
        " font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; }"
        "QPushButton:hover { border-color:#38BDF8; color:#EAF6FC; }"
        "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; font-weight:600; }"));
    connect(m_sessionZoomBtn, &QPushButton::toggled, this, [this](bool on) {
        if (WaveformWidget *w = activePlot()) {
            w->setZoomEnabled(on);
            refreshQuickBarHorizontalUi();
        }
    });
    centerViewLay->addWidget(m_sessionZoomBtn, 0, Qt::AlignVCenter);

    m_liveT0Btn = new QPushButton(QStringLiteral("▼T0"), centerViewPod);
    m_liveT0Btn->setObjectName(QStringLiteral("liveResetT0Btn"));
    m_liveT0Btn->setFixedHeight(kRow2H);
    m_liveT0Btn->setCursor(Qt::PointingHandCursor);
    m_liveT0Btn->setToolTip(QStringLiteral("将水平视窗对齐到当前触发参考位置（T0）"));
    m_liveT0Btn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#101926; color:#F5C970; border:1px solid #4A3D28;"
        " border-radius:4px; padding:0px 9px; font-size:11px; font-weight:600; min-height:24px; max-height:24px; }"
        "QPushButton:hover:enabled { border-color:#F59E0B; background:#231D14; color:#FDE68A; }"));
    connect(m_liveT0Btn, &QPushButton::clicked, this, &MainWindow::resetT0ToCenter);
    centerViewLay->addWidget(m_liveT0Btn, 0, Qt::AlignVCenter);

    stripLay->addWidget(centerViewPod, 0, Qt::AlignVCenter);
    stripLay->addStretch(5);

    // 实时/存储模式右侧容器（采集窗摘要 / 物理开关徽标 / 保存脱机默认 / 存盘胶囊）
    m_liveRightPod = new QWidget(sessionStrip);
    m_liveRightPod->setFixedHeight(kRow2H);
    auto *liveRightLay = new QHBoxLayout(m_liveRightPod);
    liveRightLay->setContentsMargins(0, 0, 0, 0);
    liveRightLay->setSpacing(6);

    m_captureTimingLabel = new QLabel(m_liveRightPod);
    m_captureTimingLabel->setObjectName(QStringLiteral("captureTiming"));
    m_captureTimingLabel->setFixedHeight(kRow2H);
    m_captureTimingLabel->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    m_captureTimingLabel->setStyleSheet(QStringLiteral(
        "color:#8FA6BF; background:transparent; border:none; padding:0px 4px;"
        " font-family:\"Consolas\", monospace; font-size:11px;"));
    liveRightLay->addWidget(m_captureTimingLabel, 0, Qt::AlignVCenter);

    m_standaloneBadge = new QLabel(QStringLiteral("● 物理开关录盘中"), m_liveRightPod);
    m_standaloneBadge->setObjectName(QStringLiteral("standaloneStatusBadge"));
    m_standaloneBadge->setFixedHeight(kRow2H);
    m_standaloneBadge->setAlignment(Qt::AlignCenter);
    m_standaloneBadge->setStyleSheet(QStringLiteral(
        "color:#FFEAEF; background:#5A1B27; border:1px solid #E85C72;"
        " border-radius:4px; padding:0px 8px; font-size:11px; font-weight:bold;"));
    m_standaloneBadge->hide();
    liveRightLay->addWidget(m_standaloneBadge, 0, Qt::AlignVCenter);

    m_saveDefaultBtn = new QPushButton(QStringLiteral("保存脱机默认"), m_liveRightPod);
    m_saveDefaultBtn->setObjectName(QStringLiteral("saveOfflineDefaultBtn"));
    m_saveDefaultBtn->setFixedHeight(kRow2H);
    m_saveDefaultBtn->setMinimumWidth(88);
    m_saveDefaultBtn->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_saveDefaultBtn->setCursor(Qt::PointingHandCursor);
    m_saveDefaultBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#142235; color:#B7DAF2; border:1px solid #325478;"
        " border-radius:4px; padding:0px 9px; font-size:11px; font-weight:bold; min-height:24px; max-height:24px; }"
        "QPushButton:hover:enabled { border-color:#44BBE6; color:#FFFFFF; background:#1B314D; }"
        "QPushButton:disabled { color:#556578; border-color:#222E3D; background:#101620; }"));
    m_saveDefaultBtn->setToolTip(QStringLiteral("将当前采集模式与全套参数保存为设备脱机默认（外部物理开关触发即按此配置录盘）"));
    connect(m_saveDefaultBtn, &QPushButton::clicked, this, &MainWindow::saveDeviceDefaultPreset);
    m_saveDefaultBtn->hide();
    liveRightLay->addWidget(m_saveDefaultBtn, 0, Qt::AlignVCenter);

    m_archiveBtn = new QPushButton(QStringLiteral("● 存盘: 关"), m_liveRightPod);
    m_archiveBtn->setObjectName(QStringLiteral("archiveAcquisition"));
    m_archiveBtn->setCheckable(true);
    m_archiveBtn->setFixedHeight(kRow2H);
    m_archiveBtn->setMinimumWidth(82);
    m_archiveBtn->setCursor(Qt::PointingHandCursor);
    m_archiveBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#101926; color:#8FA6BF; border:1px solid #2C4058;"
        " border-radius:13px; padding:0px 10px; font-size:11px; min-height:24px; max-height:24px; }"
        "QPushButton:hover:enabled { border-color:#38BDF8; color:#FFFFFF; }"
        "QPushButton:checked { background:#471A24; border-color:#F87171; color:#FFE4E6; font-weight:600; }"
        "QPushButton:disabled { color:#526478; border-color:#1B2736; background:#0B111A; }"));
    connect(m_archiveBtn, &QPushButton::toggled, this, [this](bool checked) {
        if (m_running) return;
        (m_recordingMode ? m_storageArchive : m_scopeArchive) = checked;
        updateAcquisitionControls();
    });
    liveRightLay->addWidget(m_archiveBtn, 0, Qt::AlignVCenter);
    stripLay->addWidget(m_liveRightPod, 0, Qt::AlignVCenter);

    if (auto *paramsLay = qobject_cast<QVBoxLayout *>(m_paramsCollapseBox->layout()))
        paramsLay->insertWidget(0, sessionStrip);

    updateAcquisitionControls();
    refreshScopeSummary();
    syncTopConsoleGeometry();
}

void MainWindow::setupScreenChannelMenu()
{
    auto *menu = new QMenu(m_screenChannelButton);
    auto *action = new QWidgetAction(menu);
    auto *picker = new QWidget(menu);
    auto *layout = new QGridLayout(picker);
    layout->setContentsMargins(12, 8, 12, 10);
    layout->setHorizontalSpacing(14);
    layout->setVerticalSpacing(6);
    auto *label = new QLabel(picker);
    label->setStyleSheet(QStringLiteral("color:#79DBFF; font-weight:bold;"));
    layout->addWidget(label, 0, 0, 1, 4);
    QVector<QCheckBox *> checks;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto *check = new QCheckBox(QStringLiteral("CH%1").arg(ch), picker);
        const quint32 bit = 1u << ch;
        checks.append(check);
        layout->addWidget(check, 1 + ch / 4, ch % 4);
        connect(check, &QCheckBox::toggled, this, [this, bit](bool checked) {
            auto *plot = m_plotArea->activeWidget();
            if (!plot || currentPlotArea() != m_plotArea) return;
            const quint32 mask = plot->channelMask();
            plot->setChannelMask(checked ? mask | bit : mask & ~bit);
            refreshFocusVerticalUi();
            updateCaptureTiming();
            updateMeasurements();
            if (canLiveReconfigure()) scheduleLiveReconfigure();
        });
    }
    connect(menu, &QMenu::aboutToShow, this, [this, checks, label]() {
        const auto *plot = m_plotArea->activeWidget();
        if (!plot) return;
        label->setText(QStringLiteral("屏 %1 · 显示通道").arg(m_plotArea->indexOf(plot) + 1));
        const bool archivePreviewOnly = m_running && m_sessionArchive;
        const quint32 previewMask = archivePreviewOnly ? m_acqController->activeUploadMask() : ~quint32(0);
        for (int ch = 0; ch < checks.size(); ++ch) {
            auto *check = checks.at(ch);
            const auto &channel = m_model->channel(ch);
            const quint32 bit = 1u << ch;
            const bool allowed = channel.enabled && (!archivePreviewOnly || (previewMask & bit));
            const QSignalBlocker blocker(check);
            check->setEnabled(allowed);
            check->setChecked(channel.enabled && (plot->channelMask() & bit));
            check->setStyleSheet(allowed
                ? QStringLiteral("color:%1;").arg(channel.color.name())
                : QStringLiteral("color:#75869B;"));
            check->setToolTip(!channel.enabled
                ? QStringLiteral("请先在通道管理面板启用该采集通道")
                : (archivePreviewOnly && !(previewMask & bit))
                    ? QStringLiteral("存储记录运行中，该通道未纳入本次实时预览")
                    : QString());
        }
    });
    action->setDefaultWidget(picker);
    menu->addAction(action);
    m_screenChannelButton->setMenu(menu);
}
