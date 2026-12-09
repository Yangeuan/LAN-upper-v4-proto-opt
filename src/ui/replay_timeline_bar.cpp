#include "replay_timeline_bar.h"

#include "frame_def.h"
#include "round_density_strip.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

class ReplayTimelineBar::TrackWidget : public QWidget
{
public:
    explicit TrackWidget(ReplayTimelineBar *owner)
        : QWidget(owner), m_owner(owner)
    {
        setObjectName(QStringLiteral("replayTimelineTrack"));
        setFixedHeight(40);
        setMouseTracking(true);
        setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

    void setState(const TimelineState &state)
    {
        m_state = state;
        update();
    }

    bool isHovering() const { return m_hovering; }
    double hoverPosFromStartMs() const { return m_hoverPosMs; }

protected:
    QRectF grooveRect() const
    {
        constexpr double kPadX = 6.0;
        return QRectF(kPadX, 3.0, qMax(16.0, width() - 2.0 * kPadX), 21.0);
    }

    QRectF thumbRect(const QRectF &groove) const
    {
        if (!m_state.active || m_state.durationMs <= 0.0) return {};
        const double dur = m_state.durationMs;
        const double win = qMax(0.0, m_state.windowMs);
        const double visRatio = qBound(0.0, win / dur, 1.0);
        const double minThumb = qMin(34.0, groove.width());
        const double thumbW = (visRatio >= 0.999999)
            ? groove.width()
            : qBound(minThumb, visRatio * groove.width(), groove.width());
        const double maxStart = qMax(0.0, dur - win);
        const double startFrac = (maxStart > 1e-12)
            ? qBound(0.0, m_state.viewStartFromStartMs / maxStart, 1.0)
            : 0.0;
        const double travel = qMax(0.0, groove.width() - thumbW);
        const double x = groove.left() + startFrac * travel;
        return QRectF(x, groove.top() + 1.0, thumbW, groove.height() - 2.0);
    }

    double xToStartMs(double mouseX, double grabOffsetPx) const
    {
        const QRectF groove = grooveRect();
        const QRectF thumb = thumbRect(groove);
        const double dur = m_state.durationMs;
        const double win = qMax(0.0, m_state.windowMs);
        const double maxStart = qMax(0.0, dur - win);
        if (dur <= 0.0 || maxStart <= 1e-12) return 0.0;
        const double travel = qMax(1.0, groove.width() - thumb.width());
        const double thumbLeft = qBound(groove.left(), mouseX - grabOffsetPx, groove.left() + travel);
        const double frac = qBound(0.0, (thumbLeft - groove.left()) / travel, 1.0);
        return frac * maxStart;
    }

    double xToPosFromStartMs(double mouseX) const
    {
        const QRectF groove = grooveRect();
        if (groove.width() <= 0.0 || m_state.durationMs <= 0.0) return 0.0;
        const double frac = qBound(0.0, (mouseX - groove.left()) / groove.width(), 1.0);
        return frac * m_state.durationMs;
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF groove = grooveRect();

        // 1. 进度槽底背景
        p.setPen(QPen(QColor(QStringLiteral("#27415C")), 1.0));
        p.setBrush(QColor(QStringLiteral("#08101A")));
        p.drawRoundedRect(groove, 4.0, 4.0);

        if (!m_state.active || m_state.durationMs <= 0.0) return;

        // 2. 内部刻度线（5 等分）
        constexpr int kTicks = 4;
        p.setPen(QPen(QColor(QStringLiteral("#1D334A")), 1.0));
        for (int i = 1; i < kTicks; ++i) {
            const double tx = groove.left() + groove.width() * (double(i) / kTicks);
            p.drawLine(QPointF(tx, groove.top() + 2.0), QPointF(tx, groove.bottom() - 2.0));
        }

        // 3. T0 触发点标记（若有触发且位于记录内）
        if (m_state.hasTrigger && m_state.triggerFromStartMs >= 0.0 &&
            m_state.triggerFromStartMs <= m_state.durationMs) {
            const double tRatio = m_state.triggerFromStartMs / m_state.durationMs;
            const double tx = groove.left() + tRatio * groove.width();
            p.setPen(QPen(QColor(QStringLiteral("#F59E0B")), 1.5));
            p.drawLine(QPointF(tx, groove.top() + 1.0), QPointF(tx, groove.bottom() - 1.0));
            QPolygonF tri;
            tri << QPointF(tx, groove.top() + 6.0)
                << QPointF(tx - 4.0, groove.top() + 1.0)
                << QPointF(tx + 4.0, groove.top() + 1.0);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(QStringLiteral("#FBBF24")));
            p.drawPolygon(tri);
        }

        // 4. 当前视窗大号滑块（按比例缩放且最小宽度 34px，极易拖动）
        const QRectF thumb = thumbRect(groove);
        if (thumb.width() > 0.0) {
            QLinearGradient grad(thumb.topLeft(), thumb.bottomLeft());
            if (m_dragging) {
                grad.setColorAt(0.0, QColor(QStringLiteral("#2AB4E8")));
                grad.setColorAt(1.0, QColor(QStringLiteral("#1776A0")));
            } else if (m_hoverThumb) {
                grad.setColorAt(0.0, QColor(QStringLiteral("#239ED0")));
                grad.setColorAt(1.0, QColor(QStringLiteral("#146285")));
            } else {
                grad.setColorAt(0.0, QColor(QStringLiteral("#1C82AE")));
                grad.setColorAt(1.0, QColor(QStringLiteral("#114E6B")));
            }
            p.setBrush(grad);
            p.setPen(QPen(QColor(m_dragging ? QStringLiteral("#8BE7FF")
                                            : (m_hoverThumb ? QStringLiteral("#56D2FC") : QStringLiteral("#38A8D4"))),
                          1.2));
            p.drawRoundedRect(thumb, 3.5, 3.5);

            // 滑块中央握持纹路（三条竖线）
            if (thumb.width() >= 22.0) {
                const double cx = thumb.center().x();
                const double y1 = thumb.top() + 5.0;
                const double y2 = thumb.bottom() - 5.0;
                p.setPen(QPen(QColor(235, 250, 255, 170), 1.2));
                p.drawLine(QPointF(cx - 4.0, y1), QPointF(cx - 4.0, y2));
                p.drawLine(QPointF(cx, y1), QPointF(cx, y2));
                p.drawLine(QPointF(cx + 4.0, y1), QPointF(cx + 4.0, y2));
            }
        }

        // 5. 悬停指示细线
        if (m_hovering && !m_dragging) {
            const double hx = qBound(groove.left(), m_hoverX, groove.right());
            p.setPen(QPen(QColor(135, 232, 255, 210), 1.2, Qt::DashLine));
            p.drawLine(QPointF(hx, groove.top()), QPointF(hx, groove.bottom()));
        }

        // 6. 底部时间刻度标签（0%, 25%, 50%, 75%, 100%）
        QFont f = font();
        f.setFamily(QStringLiteral("Consolas"));
        f.setPixelSize(10);
        p.setFont(f);
        p.setPen(QColor(QStringLiteral("#8BA3BC")));
        const QFontMetrics fm(f);
        const double labelTop = groove.bottom() + 2.0;
        const double labelH = height() - labelTop;
        for (int i = 0; i <= kTicks; ++i) {
            const double frac = double(i) / kTicks;
            const double posMs = frac * m_state.durationMs;
            const QString txt = m_owner->formatAxisTime(posMs);
            const int tw = fm.horizontalAdvance(txt) + 4;
            double lx = groove.left() + frac * groove.width();
            int align = Qt::AlignHCenter | Qt::AlignVCenter;
            if (i == 0) {
                align = Qt::AlignLeft | Qt::AlignVCenter;
            } else if (i == kTicks) {
                lx -= tw;
                align = Qt::AlignRight | Qt::AlignVCenter;
            } else {
                lx -= 0.5 * tw;
            }
            p.drawText(QRectF(lx, labelTop, tw, labelH), align, txt);
        }
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton || !m_state.active || m_state.durationMs <= 0.0) {
            QWidget::mousePressEvent(event);
            return;
        }
        const QRectF groove = grooveRect();
        const QRectF thumb = thumbRect(groove);
        m_dragging = true;
        setCursor(Qt::ClosedHandCursor);
        if (thumb.contains(event->pos())) {
            m_grabOffsetPx = event->pos().x() - thumb.left();
        } else {
            // 点击滑槽任意位置：将滑块中心立即对齐至点击点，并可直接拖曳
            m_grabOffsetPx = 0.5 * thumb.width();
            emit m_owner->viewStartRequested(xToStartMs(event->pos().x(), m_grabOffsetPx));
        }
        update();
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        m_hovering = true;
        m_hoverX = event->pos().x();
        m_hoverPosMs = xToPosFromStartMs(m_hoverX);
        const QRectF groove = grooveRect();
        const QRectF thumb = thumbRect(groove);
        m_hoverThumb = thumb.contains(event->pos());
        if (m_dragging) {
            emit m_owner->viewStartRequested(xToStartMs(event->pos().x(), m_grabOffsetPx));
        }
        m_owner->refreshTimelineLabels();
        update();
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && m_dragging) {
            m_dragging = false;
            setCursor(Qt::PointingHandCursor);
            update();
        }
        QWidget::mouseReleaseEvent(event);
    }

    void leaveEvent(QEvent *event) override
    {
        m_hovering = false;
        m_hoverThumb = false;
        m_owner->refreshTimelineLabels();
        update();
        QWidget::leaveEvent(event);
    }

    void wheelEvent(QWheelEvent *event) override
    {
        if (!m_state.active || m_state.durationMs <= 0.0) {
            QWidget::wheelEvent(event);
            return;
        }
        const int dy = event->angleDelta().y();
        const int dx = event->angleDelta().x();
        const int delta = (dy != 0) ? dy : dx;
        if (delta != 0) {
            m_owner->stepViewByFraction(delta > 0 ? -0.25 : 0.25);
            event->accept();
            return;
        }
        QWidget::wheelEvent(event);
    }

private:
    ReplayTimelineBar *m_owner = nullptr;
    TimelineState m_state;
    bool m_dragging = false;
    bool m_hovering = false;
    bool m_hoverThumb = false;
    double m_grabOffsetPx = 0.0;
    double m_hoverX = 0.0;
    double m_hoverPosMs = 0.0;
};

ReplayTimelineBar::ReplayTimelineBar(QWidget *parent)
    : QFrame(parent)
{
    setObjectName(QStringLiteral("replayTimelineBar"));
    setStyleSheet(QStringLiteral(
        "QFrame#replayTimelineBar { background:#0B131F; border:1px solid #223852; border-radius:4px; }"
        "QFrame#replayRoundNavBar { background:#0E1B2B; border-bottom:1px solid #1E344D;"
        " border-top-left-radius:3px; border-top-right-radius:3px; }"
        "QFrame#replayTimelineBar QPushButton { background:#152436; color:#CEE2F5;"
        " border:1px solid #304A68; border-radius:3px; padding:1px 7px; font-size:11px; font-weight:bold; }"
        "QFrame#replayTimelineBar QPushButton:hover:enabled { border-color:#44BCE8; background:#1C344D; color:#FFFFFF; }"
        "QFrame#replayTimelineBar QPushButton:disabled { color:#55687D; border-color:#203042; background:#0F1824; }"
        "QFrame#replayTimelineBar QSpinBox { background:#09111B; color:#E8F4FF;"
        " border:1px solid #304A68; border-radius:3px; padding:1px 4px; font-family:\"Consolas\", monospace; font-size:11px; }"
        "QFrame#replayTimelineBar QCheckBox { color:#B9D3EB; font-size:11px; spacing:5px; }"));

    auto *rootLay = new QVBoxLayout(this);
    rootLay->setContentsMargins(0, 0, 0, 0);
    rootLay->setSpacing(0);

    // ---- Row A: 多轮触发导航条 ----
    m_roundStrip = new QFrame(this);
    m_roundStrip->setObjectName(QStringLiteral("replayRoundNavBar"));
    m_roundStrip->setFixedHeight(32);
    auto *rLay = new QHBoxLayout(m_roundStrip);
    rLay->setContentsMargins(8, 3, 8, 3);
    rLay->setSpacing(5);

    m_firstRoundBtn = new QPushButton(QStringLiteral("|◀"), m_roundStrip);
    m_firstRoundBtn->setObjectName(QStringLiteral("replayFirstRoundBtn"));
    m_firstRoundBtn->setFixedSize(26, 22);
    m_firstRoundBtn->setToolTip(QStringLiteral("跳到首轮 (Home)"));
    m_firstRoundBtn->setCursor(Qt::PointingHandCursor);
    connect(m_firstRoundBtn, &QPushButton::clicked, this, [this]() {
        stopAutoPlay();
        jumpToEdgeRound(false);
    });
    rLay->addWidget(m_firstRoundBtn);

    m_prevRoundBtn = new QPushButton(QStringLiteral("◀ 上一轮"), m_roundStrip);
    m_prevRoundBtn->setObjectName(QStringLiteral("replayPrevRoundBtn"));
    m_prevRoundBtn->setFixedHeight(22);
    m_prevRoundBtn->setCursor(Qt::PointingHandCursor);
    connect(m_prevRoundBtn, &QPushButton::clicked, this, [this]() {
        stopAutoPlay();
        jumpRelativeRound(-1);
    });
    rLay->addWidget(m_prevRoundBtn);

    m_roundSpin = new QSpinBox(m_roundStrip);
    m_roundSpin->setObjectName(QStringLiteral("replayRoundSpin"));
    m_roundSpin->setFixedHeight(22);
    m_roundSpin->setMinimumWidth(68);
    m_roundSpin->setRange(1, 1);
    m_roundSpin->setKeyboardTracking(false);
    connect(m_roundSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int val) {
        if (val > 0 && quint32(val) != m_roundState.currentRound) {
            stopAutoPlay();
            emit roundRequested(quint32(val));
        }
    });
    rLay->addWidget(m_roundSpin);

    m_roundTotalLbl = new QLabel(QStringLiteral("/ 0"), m_roundStrip);
    m_roundTotalLbl->setStyleSheet(QStringLiteral("color:#8FB2D1; font-family:\"Consolas\", monospace; font-size:11px;"));
    rLay->addWidget(m_roundTotalLbl);

    m_nextRoundBtn = new QPushButton(QStringLiteral("下一轮 ▶"), m_roundStrip);
    m_nextRoundBtn->setObjectName(QStringLiteral("replayNextRoundBtn"));
    m_nextRoundBtn->setFixedHeight(22);
    m_nextRoundBtn->setCursor(Qt::PointingHandCursor);
    connect(m_nextRoundBtn, &QPushButton::clicked, this, [this]() {
        stopAutoPlay();
        jumpRelativeRound(+1);
    });
    rLay->addWidget(m_nextRoundBtn);

    m_lastRoundBtn = new QPushButton(QStringLiteral("▶|"), m_roundStrip);
    m_lastRoundBtn->setObjectName(QStringLiteral("replayLastRoundBtn"));
    m_lastRoundBtn->setFixedSize(26, 22);
    m_lastRoundBtn->setToolTip(QStringLiteral("跳到末轮 (End)"));
    m_lastRoundBtn->setCursor(Qt::PointingHandCursor);
    connect(m_lastRoundBtn, &QPushButton::clicked, this, [this]() {
        stopAutoPlay();
        jumpToEdgeRound(true);
    });
    rLay->addWidget(m_lastRoundBtn);

    // 自动轮播播放键 + 倍速
    m_playBtn = new QPushButton(QStringLiteral("▶ 轮播"), m_roundStrip);
    m_playBtn->setObjectName(QStringLiteral("replayAutoPlayBtn"));
    m_playBtn->setCheckable(true);
    m_playBtn->setFixedHeight(22);
    m_playBtn->setCursor(Qt::PointingHandCursor);
    m_playBtn->setToolTip(QStringLiteral("按设定速率自动连续翻阅各触发轮次（配合预取缓存流畅播放）"));
    m_playBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#112B22; color:#6EE7B7; border:1px solid #1E6B50; border-radius:4px; padding:0 8px; font-size:11px; font-weight:bold; }"
        "QPushButton:hover:enabled { border-color:#34D399; background:#15382C; }"
        "QPushButton:checked { background:#3B2412; color:#FBBF24; border-color:#D97706; }"));
    rLay->addWidget(m_playBtn);

    m_playSpeedCombo = new QComboBox(m_roundStrip);
    m_playSpeedCombo->setObjectName(QStringLiteral("replayPlaySpeedCombo"));
    m_playSpeedCombo->setFixedHeight(22);
    m_playSpeedCombo->addItem(QStringLiteral("1 轮/s"), 1000);
    m_playSpeedCombo->addItem(QStringLiteral("5 轮/s"), 200);
    m_playSpeedCombo->addItem(QStringLiteral("10 轮/s"), 100);
    m_playSpeedCombo->addItem(QStringLiteral("25 轮/s"), 40);
    m_playSpeedCombo->setCurrentIndex(1); // 默认 5 轮/s
    m_playSpeedCombo->setStyleSheet(QStringLiteral(
        "QComboBox { background:#0B131F; color:#CBE0F5; border:1px solid #2A4059; border-radius:4px; padding:0 6px; font-size:11px; }"));
    rLay->addWidget(m_playSpeedCombo);

    connect(m_playBtn, &QPushButton::toggled, this, [this](bool on) {
        m_playBtn->setText(on ? QStringLiteral("⏸ 暂停") : QStringLiteral("▶ 轮播"));
        if (on) {
            updatePlayTimerInterval();
            m_playTimer.start();
        } else {
            m_playTimer.stop();
        }
    });
    connect(m_playSpeedCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        updatePlayTimerInterval();
    });
    connect(&m_playTimer, &QTimer::timeout, this, [this]() {
        if (!m_roundState.active || !jumpRelativeRound(+1)) {
            stopAutoPlay();
        }
    });

    m_onlyEdgeCheck = new QCheckBox(QStringLiteral("仅边沿"), m_roundStrip);
    m_onlyEdgeCheck->setObjectName(QStringLiteral("replayOnlyEdgeCheck"));
    m_onlyEdgeCheck->setToolTip(QStringLiteral("勾选后「上一轮 / 下一轮 / 自动轮播」仅在真实边沿触发轮次间跳转"));
    connect(m_onlyEdgeCheck, &QCheckBox::toggled, this, [this](bool checked) {
        refreshRoundNavUi();
        emit onlyEdgeFilterChanged(checked);
    });
    rLay->addWidget(m_onlyEdgeCheck);

    m_roundEventPill = new QLabel(m_roundStrip);
    m_roundEventPill->setObjectName(QStringLiteral("replayRoundEventPill"));
    m_roundEventPill->setStyleSheet(QStringLiteral(
        "color:#67E8F9; background:#102D3E; border:1px solid #2281A3;"
        " border-radius:4px; padding:1px 7px; font-size:11px; font-weight:bold;"));
    rLay->addWidget(m_roundEventPill);

    m_roundMetaLbl = new QLabel(m_roundStrip);
    m_roundMetaLbl->setObjectName(QStringLiteral("replayRoundMeta"));
    m_roundMetaLbl->setStyleSheet(QStringLiteral(
        "color:#D4E6F7; font-family:\"Consolas\", monospace; font-size:11px;"));
    rLay->addWidget(m_roundMetaLbl, 1);

    m_roundStrip->hide();
    rootLay->addWidget(m_roundStrip);

    // ---- Row A2: 轮次密度总览时间轴（万轮浓缩为一屏色带） ----
    m_densityRow = new QFrame(this);
    m_densityRow->setObjectName(QStringLiteral("replayDensityRow"));
    m_densityRow->setFixedHeight(28);
    m_densityRow->setStyleSheet(QStringLiteral(
        "QFrame#replayDensityRow { background:#0B1421; border-bottom:1px solid #1C2E44; }"));
    auto *dLay = new QHBoxLayout(m_densityRow);
    dLay->setContentsMargins(8, 1, 8, 1);
    dLay->setSpacing(6);

    auto *modeWrap = new QWidget(m_densityRow);
    auto *modeLay = new QHBoxLayout(modeWrap);
    modeLay->setContentsMargins(0, 0, 0, 0);
    modeLay->setSpacing(0);
    auto *modeGrp = new QButtonGroup(modeWrap);
    m_densityByTimeBtn = new QPushButton(QStringLiteral("按时间"), modeWrap);
    m_densityByIdxBtn = new QPushButton(QStringLiteral("按序号"), modeWrap);
    for (int i = 0; i < 2; ++i) {
        auto *b = (i == 0) ? m_densityByTimeBtn : m_densityByIdxBtn;
        b->setCheckable(true);
        b->setFixedHeight(20);
        const QString rad = (i == 0)
            ? QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px; border-right:none;")
            : QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px;");
        b->setStyleSheet(QStringLiteral(
            "QPushButton { background:#0E1724; color:#7E95AE; border:1px solid #24384E; padding:0 6px; font-size:10px; %1 }"
            "QPushButton:hover { color:#E2F1FC; border-color:#38BDF8; }"
            "QPushButton:checked { background:#133248; color:#7DD3FC; border-color:#38BDF8; font-weight:bold; }")
            .arg(rad));
        modeGrp->addButton(b, i);
        modeLay->addWidget(b);
    }
    m_densityByTimeBtn->setChecked(true);
    dLay->addWidget(modeWrap, 0);

    m_densityStrip = new RoundDensityStrip(m_densityRow);
    connect(m_densityByTimeBtn, &QPushButton::clicked, this, [this]() {
        m_densityStrip->setAxisMode(RoundDensityStrip::ByTime);
    });
    connect(m_densityByIdxBtn, &QPushButton::clicked, this, [this]() {
        m_densityStrip->setAxisMode(RoundDensityStrip::ByIndex);
    });
    connect(m_densityStrip, &RoundDensityStrip::roundSelected, this, [this](quint32 r) {
        stopAutoPlay();
        emit roundRequested(r);
    });
    dLay->addWidget(m_densityStrip, 1);

    m_densityRow->hide();
    rootLay->addWidget(m_densityRow);

    // ---- Row B: 全宽大号时间进度条 ----
    auto *body = new QWidget(this);
    auto *bodyLay = new QVBoxLayout(body);
    bodyLay->setContentsMargins(8, 4, 8, 3);
    bodyLay->setSpacing(2);

    auto *infoRow = new QHBoxLayout;
    infoRow->setContentsMargins(0, 0, 0, 0);
    infoRow->setSpacing(5);

    auto makeNavBtn = [&](const QString &text, const QString &objName, const QString &tip, int w = 28) {
        auto *b = new QPushButton(text, body);
        b->setObjectName(objName);
        b->setFixedHeight(22);
        if (w > 0) b->setFixedWidth(w);
        b->setToolTip(tip);
        b->setCursor(Qt::PointingHandCursor);
        infoRow->addWidget(b);
        return b;
    };

    m_jumpStartBtn = makeNavBtn(QStringLiteral("|◀"), QStringLiteral("timelineJumpStartBtn"),
                                QStringLiteral("跳到记录起点"), 30);
    m_stepLeftBtn  = makeNavBtn(QStringLiteral("◀"), QStringLiteral("timelineStepLeftBtn"),
                                QStringLiteral("向左翻页（80% 视窗宽度）"), 26);
    m_stepRightBtn = makeNavBtn(QStringLiteral("▶"), QStringLiteral("timelineStepRightBtn"),
                                QStringLiteral("向右翻页（80% 视窗宽度）"), 26);
    m_jumpEndBtn   = makeNavBtn(QStringLiteral("▶|"), QStringLiteral("timelineJumpEndBtn"),
                                QStringLiteral("跳到记录末尾"), 30);
    m_fitFullBtn   = makeNavBtn(QStringLiteral("全览"), QStringLiteral("timelineFitFullBtn"),
                                QStringLiteral("缩放并显示整条记录全貌"), 44);

    connect(m_jumpStartBtn, &QPushButton::clicked, this, [this]() {
        if (m_state.active) emit viewStartRequested(0.0);
    });
    connect(m_stepLeftBtn, &QPushButton::clicked, this, [this]() { stepViewByFraction(-0.8); });
    connect(m_stepRightBtn, &QPushButton::clicked, this, [this]() { stepViewByFraction(+0.8); });
    connect(m_jumpEndBtn, &QPushButton::clicked, this, [this]() {
        if (m_state.active) emit viewStartRequested(qMax(0.0, m_state.durationMs - m_state.windowMs));
    });
    connect(m_fitFullBtn, &QPushButton::clicked, this, &ReplayTimelineBar::fitFullRequested);

    m_windowRangeLbl = new QLabel(body);
    m_windowRangeLbl->setObjectName(QStringLiteral("replayTimelineWindowLabel"));
    m_windowRangeLbl->setStyleSheet(QStringLiteral(
        "color:#E4F3FF; font-family:\"Consolas\", monospace; font-size:12px; font-weight:bold; padding-left:6px;"));
    infoRow->addWidget(m_windowRangeLbl, 1);

    m_hoverTimeLbl = new QLabel(body);
    m_hoverTimeLbl->setObjectName(QStringLiteral("replayTimelineHoverLabel"));
    m_hoverTimeLbl->setStyleSheet(QStringLiteral(
        "color:#67D7FF; font-family:\"Consolas\", monospace; font-size:11px;"));
    infoRow->addWidget(m_hoverTimeLbl);

    bodyLay->addLayout(infoRow);

    m_track = new TrackWidget(this);
    bodyLay->addWidget(m_track);

    rootLay->addWidget(body);
    hide();
}

QWidget *ReplayTimelineBar::timelineTrackWidget() const { return m_track; }

void ReplayTimelineBar::setTimelineState(const TimelineState &state)
{
    m_state = state;
    if (m_track) m_track->setState(state);
    const bool hasAny = m_state.active || m_roundState.active;
    setVisible(hasAny);
    refreshTimelineLabels();
}

void ReplayTimelineBar::setRoundNavState(const RoundNavState &state)
{
    if (m_roundState.recordId != state.recordId || !state.active)
        stopAutoPlay();
    m_roundState = state;
    m_roundStrip->setVisible(m_roundState.active);
    const bool showDensity = m_roundState.active && m_roundState.rounds && m_roundState.rounds->size() > 1;
    if (m_densityRow) m_densityRow->setVisible(showDensity);
    if (m_densityStrip) {
        if (showDensity)
            m_densityStrip->setRounds(m_roundState.recordInfo, m_roundState.rounds,
                                      m_roundState.roundsVersion, m_roundState.currentRound);
        else
            m_densityStrip->clear();
    }
    const bool hasAny = m_state.active || m_roundState.active;
    setVisible(hasAny);
    refreshRoundNavUi();
}

void ReplayTimelineBar::stopAutoPlay()
{
    m_playTimer.stop();
    if (m_playBtn && m_playBtn->isChecked()) {
        const QSignalBlocker blk(m_playBtn);
        m_playBtn->setChecked(false);
        m_playBtn->setText(QStringLiteral("▶ 轮播"));
    }
}

void ReplayTimelineBar::updatePlayTimerInterval()
{
    const int ms = m_playSpeedCombo ? qMax(30, m_playSpeedCombo->currentData().toInt()) : 200;
    m_playTimer.setInterval(ms);
}

void ReplayTimelineBar::clear()
{
    stopAutoPlay();
    m_state = {};
    m_roundState = {};
    m_cachedRoundsPtr = nullptr;
    m_cachedRoundsVersion = 0;
    m_cachedEdgeCount = -1;
    if (m_track) m_track->setState(m_state);
    if (m_densityStrip) m_densityStrip->clear();
    if (m_densityRow) m_densityRow->hide();
    m_roundStrip->hide();
    hide();
}

bool ReplayTimelineBar::onlyEdgeFilter() const
{
    return m_onlyEdgeCheck && m_onlyEdgeCheck->isChecked();
}

void ReplayTimelineBar::setOnlyEdgeFilter(bool enabled)
{
    if (!m_onlyEdgeCheck) return;
    const QSignalBlocker block(m_onlyEdgeCheck);
    m_onlyEdgeCheck->setChecked(enabled);
    refreshRoundNavUi();
}

QString ReplayTimelineBar::formatRelativeMs(double ms, double spanHintMs, bool showPlusSign)
{
    const double absMs = std::fabs(ms);
    const double ref = qMax(absMs, std::fabs(spanHintMs));
    const QString sign = (ms < -1e-12) ? QStringLiteral("-")
                       : (showPlusSign && ms > 1e-12 ? QStringLiteral("+") : QString());

    if (ref >= 60000.0) {
        const qint64 totalMs = qRound64(absMs);
        const qint64 hours = totalMs / 3600000LL;
        const qint64 mins = (totalMs % 3600000LL) / 60000LL;
        const qint64 secs = (totalMs % 60000LL) / 1000LL;
        const qint64 remMs = totalMs % 1000LL;
        if (hours > 0) {
            return QStringLiteral("%1%2:%3:%4.%5")
                .arg(sign)
                .arg(hours)
                .arg(mins, 2, 10, QLatin1Char('0'))
                .arg(secs, 2, 10, QLatin1Char('0'))
                .arg(remMs, 3, 10, QLatin1Char('0'));
        }
        return QStringLiteral("%1%2:%3.%4")
            .arg(sign)
            .arg(mins, 2, 10, QLatin1Char('0'))
            .arg(secs, 2, 10, QLatin1Char('0'))
            .arg(remMs, 3, 10, QLatin1Char('0'));
    }
    if (ref >= 1000.0) {
        const int dec = (spanHintMs > 0.0 && spanHintMs < 10.0) ? 4 : 3;
        return QStringLiteral("%1%2 s").arg(sign).arg(absMs / 1000.0, 0, 'f', dec);
    }
    if (ref >= 1.0) {
        const int dec = (spanHintMs > 0.0 && spanHintMs < 0.05) ? 4 : 3;
        return QStringLiteral("%1%2 ms").arg(sign).arg(absMs, 0, 'f', dec);
    }
    if (ref >= 0.001) {
        return QStringLiteral("%1%2 µs").arg(sign).arg(absMs * 1000.0, 0, 'f', 2);
    }
    return QStringLiteral("%1%2 ns").arg(sign).arg(absMs * 1e6, 0, 'f', 0);
}

QString ReplayTimelineBar::formatAbsoluteUtcNs(qint64 utcNs, double spanHintMs)
{
    if (utcNs < 0) return QStringLiteral("--");
    const int fracDigits = (spanHintMs > 0.0 && spanHintMs < 5.0) ? 6 : 3;
    return formatDisplayEpochNsClock(utcNs, fracDigits, false);
}

void ReplayTimelineBar::refreshDisplayTimeZone()
{
    refreshTimelineLabels();
    refreshRoundNavUi();
}

QString ReplayTimelineBar::formatDeltaNs(qint64 deltaNs)
{
    const double ms = double(deltaNs) / 1e6;
    return formatRelativeMs(ms, std::fabs(ms), true);
}

QString ReplayTimelineBar::formatEventTag(int triggerEvent)
{
    switch (triggerEvent) {
    case FRAME_TRIGGER_EVENT_EDGE:   return QStringLiteral("边沿触发");
    case FRAME_TRIGGER_EVENT_AUTO:   return QStringLiteral("自动触发");
    case FRAME_TRIGGER_EVENT_FORCED:   return QStringLiteral("强制触发");
    case FRAME_TRIGGER_EVENT_SOFTWARE: return QStringLiteral("软件触发");
    default:                           return QStringLiteral("触发");
    }
}

QString ReplayTimelineBar::formatAxisTime(double posFromStartMs) const
{
    const double axisMs = posFromStartMs - (m_state.hasTrigger ? m_state.triggerFromStartMs : 0.0);
    if (m_state.absoluteTime && m_state.baseUtcEpochNs >= 0) {
        const qint64 utcNs = m_state.baseUtcEpochNs + qint64(std::llround(axisMs * 1000000.0));
        return formatAbsoluteUtcNs(utcNs, m_state.windowMs);
    }
    return formatRelativeMs(axisMs, m_state.durationMs, m_state.hasTrigger && m_state.triggerFromStartMs > 0.0);
}

void ReplayTimelineBar::refreshTimelineLabels()
{
    if (!m_state.active || m_state.durationMs <= 0.0) {
        m_windowRangeLbl->setText(QStringLiteral("未加载回放记录"));
        m_hoverTimeLbl->clear();
        for (auto *b : {m_jumpStartBtn, m_stepLeftBtn, m_stepRightBtn, m_jumpEndBtn, m_fitFullBtn})
            b->setEnabled(false);
        return;
    }

    const double dur = m_state.durationMs;
    const double win = qMax(0.0, m_state.windowMs);
    const double startPos = qBound(0.0, m_state.viewStartFromStartMs, dur);
    const double endPos = qBound(startPos, startPos + win, dur);
    const bool canPan = (dur > win + 1e-9);

    m_jumpStartBtn->setEnabled(canPan && startPos > 1e-6);
    m_stepLeftBtn->setEnabled(canPan && startPos > 1e-6);
    m_stepRightBtn->setEnabled(canPan && endPos < dur - 1e-6);
    m_jumpEndBtn->setEnabled(canPan && endPos < dur - 1e-6);
    m_fitFullBtn->setEnabled(true);

    const double pct = qBound(0.0, (0.5 * (startPos + endPos)) / dur * 100.0, 100.0);
    const QString startTxt = formatAxisTime(startPos);
    const QString endTxt = formatAxisTime(endPos);
    const QString winTxt = formatRelativeMs(win, win, false);
    const QString durTxt = formatRelativeMs(dur, dur, false);

    const QString tzTag = (m_state.absoluteTime && m_state.baseUtcEpochNs >= 0)
        ? QStringLiteral(" (%1)").arg(displayTimeZoneShortLabel(m_state.baseUtcEpochNs))
        : QString();
    m_windowRangeLbl->setText(QStringLiteral("视窗 %1 ~ %2%3  ·  窗宽 %4 / 总长 %5 (%6%)")
        .arg(startTxt, endTxt, tzTag, winTxt, durTxt).arg(pct, 0, 'f', 1));

    if (m_track && m_track->isHovering()) {
        const double hoverMs = m_track->hoverPosFromStartMs();
        const double hoverPct = qBound(0.0, hoverMs / dur * 100.0, 100.0);
        m_hoverTimeLbl->setStyleSheet(QStringLiteral(
            "color:#67E8F9; font-family:\"Consolas\", monospace; font-size:12px; font-weight:bold;"));
        m_hoverTimeLbl->setText(QStringLiteral("指向 %1 (%2%)")
            .arg(formatAxisTime(hoverMs)).arg(hoverPct, 0, 'f', 1));
    } else {
        m_hoverTimeLbl->setStyleSheet(QStringLiteral(
            "color:#7D96B0; font-size:11px;"));
        m_hoverTimeLbl->setText(QStringLiteral("点击跳转 · 拖动滑块 · 滚轮平移"));
    }
}

int ReplayTimelineBar::findRoundIndex(quint32 round) const
{
    if (!m_roundState.rounds || m_roundState.rounds->isEmpty()) return -1;
    const auto &vec = *m_roundState.rounds;
    const auto it = std::lower_bound(vec.cbegin(), vec.cend(), round,
        [](const SmbRoundMeta &m, quint32 r) { return m.round < r; });
    if (it != vec.cend() && it->round == round) return int(it - vec.cbegin());
    return -1;
}

bool ReplayTimelineBar::matchesRoundFilter(const SmbRoundMeta &meta) const
{
    if (!m_roundState.allMetadataLoaded || !onlyEdgeFilter()) return true;
    return meta.triggerEvent == FRAME_TRIGGER_EVENT_EDGE;
}

void ReplayTimelineBar::refreshRoundNavUi()
{
    if (!m_roundState.active) {
        m_roundStrip->hide();
        return;
    }

    const QVector<SmbRoundMeta> *roundsPtr = m_roundState.rounds.get();
    const bool hasRounds = (roundsPtr && !roundsPtr->isEmpty());
    const int count = hasRounds
        ? roundsPtr->size()
        : qMax(m_roundState.fallbackTotalRounds, int(m_roundState.currentRound));
    const int minRound = hasRounds ? int(roundsPtr->first().round) : 1;
    const int maxRound = hasRounds ? int(roundsPtr->last().round) : qMax(1, count);

    {
        const QSignalBlocker block(m_roundSpin);
        m_roundSpin->setRange(minRound, qMax(minRound, maxRound));
        if (m_roundState.currentRound > 0)
            m_roundSpin->setValue(int(m_roundState.currentRound));
    }
    m_roundTotalLbl->setText(QStringLiteral("/ %1 次").arg(count));

    // 仅在轮次元数据完整且版本变化时重算边沿统计（避免平移缩放时 O(N) 重扫）
    if (m_roundState.allMetadataLoaded && hasRounds) {
        if (m_cachedRoundsPtr != roundsPtr || m_cachedRoundsVersion != m_roundState.roundsVersion ||
            m_cachedEdgeCount < 0) {
            int edgeCount = 0;
            for (const auto &m : *roundsPtr) {
                if (m.triggerEvent == FRAME_TRIGGER_EVENT_EDGE) ++edgeCount;
            }
            m_cachedRoundsPtr = roundsPtr;
            m_cachedRoundsVersion = m_roundState.roundsVersion;
            m_cachedEdgeCount = edgeCount;
        }
        m_onlyEdgeCheck->setEnabled(true);
        m_onlyEdgeCheck->setText(QStringLiteral("仅跳边沿 (%1)").arg(m_cachedEdgeCount));
        m_onlyEdgeCheck->setToolTip(
            QStringLiteral("勾选后「上一次 / 下一次」仅在真实边沿触发轮次间跳转，跳过自动/强制触发"));
    } else {
        m_onlyEdgeCheck->setEnabled(false);
        m_onlyEdgeCheck->setText(QStringLiteral("仅跳边沿"));
        m_onlyEdgeCheck->setToolTip(
            QStringLiteral("当前记录未生成 rounds.csv 轮次索引，仅支持按序号跳转；新录制的触发记录自动生成索引"));
    }

    // 计算当前轮次是否有上一轮 / 下一轮
    bool hasPrev = false;
    bool hasNext = false;
    const int curIdx = findRoundIndex(m_roundState.currentRound);
    if (curIdx >= 0 && m_roundState.allMetadataLoaded) {
        for (int i = curIdx - 1; i >= 0; --i) {
            if (matchesRoundFilter(roundsPtr->at(i))) { hasPrev = true; break; }
        }
        for (int i = curIdx + 1; i < roundsPtr->size(); ++i) {
            if (matchesRoundFilter(roundsPtr->at(i))) { hasNext = true; break; }
        }
    } else if (curIdx >= 0) {
        hasPrev = (curIdx > 0);
        hasNext = (curIdx + 1 < roundsPtr->size());
    } else {
        hasPrev = (int(m_roundState.currentRound) > minRound);
        hasNext = (int(m_roundState.currentRound) < maxRound);
    }
    m_prevRoundBtn->setEnabled(hasPrev);
    m_nextRoundBtn->setEnabled(hasNext);
    if (m_firstRoundBtn) m_firstRoundBtn->setEnabled(hasPrev);
    if (m_lastRoundBtn) m_lastRoundBtn->setEnabled(hasNext);
    if (m_playBtn) m_playBtn->setEnabled(hasNext || m_playTimer.isActive());

    const SmbRoundMeta *curPtr = nullptr;
    if (curIdx >= 0 && roundsPtr->at(curIdx).valid) {
        curPtr = &roundsPtr->at(curIdx);
    } else if (m_roundState.currentRoundMeta.valid &&
               m_roundState.currentRoundMeta.round == m_roundState.currentRound) {
        curPtr = &m_roundState.currentRoundMeta;
    }

    if (curPtr) {
        const auto &cur = *curPtr;
        m_roundEventPill->setText(formatEventTag(cur.triggerEvent));
        if (cur.triggerEvent == FRAME_TRIGGER_EVENT_EDGE) {
            m_roundEventPill->setStyleSheet(QStringLiteral(
                "color:#67E8F9; background:#102D3E; border:1px solid #2281A3;"
                " border-radius:3px; padding:1px 7px; font-size:11px; font-weight:bold;"));
        } else if (cur.triggerEvent == FRAME_TRIGGER_EVENT_AUTO) {
            m_roundEventPill->setStyleSheet(QStringLiteral(
                "color:#FDE68A; background:#36270B; border:1px solid #B45309;"
                " border-radius:3px; padding:1px 7px; font-size:11px; font-weight:bold;"));
        } else if (cur.triggerEvent == FRAME_TRIGGER_EVENT_FORCED) {
            m_roundEventPill->setStyleSheet(QStringLiteral(
                "color:#FDBA74; background:#3D1E0E; border:1px solid #C2410C;"
                " border-radius:3px; padding:1px 7px; font-size:11px; font-weight:bold;"));
        } else {
            m_roundEventPill->setStyleSheet(QStringLiteral(
                "color:#CBD5E1; background:#1E293B; border:1px solid #475569;"
                " border-radius:3px; padding:1px 7px; font-size:11px; font-weight:bold;"));
        }

        QStringList metaParts;
        if (hasRounds && roundsPtr->first().valid &&
            cur.triggerEpochNs >= 0 && roundsPtr->first().triggerEpochNs >= 0) {
            metaParts << QStringLiteral("距首轮 %1")
                .arg(formatDeltaNs(cur.triggerEpochNs - roundsPtr->first().triggerEpochNs));
        }
        if (curIdx > 0 && roundsPtr->at(curIdx - 1).valid) {
            const auto &prev = roundsPtr->at(curIdx - 1);
            if (cur.triggerEpochNs >= 0 && prev.triggerEpochNs >= 0) {
                metaParts << QStringLiteral("距上轮 Δ%1").arg(formatDeltaNs(cur.triggerEpochNs - prev.triggerEpochNs));
            }
        }
        qint64 utcNs = -1;
        if (cur.triggerEpochNs >= 0) {
            utcNs = m_roundState.recordInfo.toUtcEpochNs(cur.triggerEpochNs);
        } else {
            parseUtcIsoNs(cur.triggerIso, utcNs);
        }
        if (utcNs >= 0) {
            metaParts << QStringLiteral("时刻 %1 (%2)")
                .arg(formatAbsoluteUtcNs(utcNs, 10.0), displayTimeZoneShortLabel(utcNs));
        }
        if (m_roundState.cacheHit) {
            metaParts << QStringLiteral("⚡缓存命中");
        }
        m_roundMetaLbl->setText(metaParts.isEmpty()
            ? QStringLiteral("测试 #%1 · 第 %2 次触发").arg(m_roundState.recordId).arg(cur.round)
            : metaParts.join(QStringLiteral("  ·  ")));
    } else {
        m_roundEventPill->setText(m_roundState.loading ? QStringLiteral("读取轮次中...") : QStringLiteral("触发运行"));
        m_roundEventPill->setStyleSheet(QStringLiteral(
            "color:#CBD5E1; background:#1E293B; border:1px solid #475569;"
            " border-radius:3px; padding:1px 7px; font-size:11px; font-weight:bold;"));
        m_roundMetaLbl->setText(QStringLiteral("测试 #%1 · 第 %2 次触发")
            .arg(m_roundState.recordId).arg(m_roundState.currentRound));
    }
}

void ReplayTimelineBar::stepViewByFraction(double fraction)
{
    if (!m_state.active || m_state.durationMs <= 0.0) return;
    const double win = qMax(0.0, m_state.windowMs);
    const double maxStart = qMax(0.0, m_state.durationMs - win);
    if (maxStart <= 1e-12) return;
    const double delta = win * fraction;
    const double nextStart = qBound(0.0, m_state.viewStartFromStartMs + delta, maxStart);
    emit viewStartRequested(nextStart);
}

bool ReplayTimelineBar::jumpRelativeRound(int direction)
{
    if (!m_roundState.active || direction == 0) return false;
    const QVector<SmbRoundMeta> *roundsPtr = m_roundState.rounds.get();
    const int curIdx = findRoundIndex(m_roundState.currentRound);
    if (curIdx >= 0 && roundsPtr) {
        if (m_roundState.allMetadataLoaded) {
            for (int i = curIdx + direction; i >= 0 && i < roundsPtr->size(); i += direction) {
                if (matchesRoundFilter(roundsPtr->at(i))) {
                    emit roundRequested(roundsPtr->at(i).round);
                    return true;
                }
            }
            return false;
        }
        const int nextIdx = curIdx + direction;
        if (nextIdx >= 0 && nextIdx < roundsPtr->size()) {
            emit roundRequested(roundsPtr->at(nextIdx).round);
            return true;
        }
        return false;
    }
    const int target = int(m_roundState.currentRound) + direction;
    const int maxR = (roundsPtr && !roundsPtr->isEmpty())
        ? int(roundsPtr->last().round)
        : qMax(m_roundState.fallbackTotalRounds, int(m_roundState.currentRound));
    if (target >= 1 && target <= maxR) {
        emit roundRequested(quint32(target));
        return true;
    }
    return false;
}

void ReplayTimelineBar::jumpToEdgeRound(bool toEnd)
{
    if (!m_roundState.active) return;
    const QVector<SmbRoundMeta> *roundsPtr = m_roundState.rounds.get();
    if (roundsPtr && !roundsPtr->isEmpty()) {
        if (m_roundState.allMetadataLoaded) {
            if (!toEnd) {
                for (int i = 0; i < roundsPtr->size(); ++i) {
                    if (matchesRoundFilter(roundsPtr->at(i))) {
                        emit roundRequested(roundsPtr->at(i).round);
                        return;
                    }
                }
            } else {
                for (int i = roundsPtr->size() - 1; i >= 0; --i) {
                    if (matchesRoundFilter(roundsPtr->at(i))) {
                        emit roundRequested(roundsPtr->at(i).round);
                        return;
                    }
                }
            }
        }
        emit roundRequested(toEnd ? roundsPtr->last().round : roundsPtr->first().round);
        return;
    }
    const int maxR = qMax(1, qMax(m_roundState.fallbackTotalRounds, int(m_roundState.currentRound)));
    emit roundRequested(toEnd ? quint32(maxR) : 1u);
}
