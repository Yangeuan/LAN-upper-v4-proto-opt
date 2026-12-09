#include "plotarea.h"
#include "waveformmodel.h"

#include <QSplitter>
#include <QVBoxLayout>

// ============================================================================
// 构造
// ============================================================================
PlotArea::PlotArea(WaveformModel *model, QWidget *parent)
    : QWidget(parent),
      m_model(model),
      m_mode(Single),
      m_splitter(nullptr),
      m_activeWidget(nullptr),
      m_timeScaleMs(model ? model->timeScaleMs() : 1.0),
      m_voltPerDiv(1.0),
      m_cursorMode(WaveformWidget::CursorOff),
      m_trigLevelV(0.0)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    rebuild();
}

// ============================================================================
// 分屏切换
// ============================================================================
void PlotArea::setMode(Mode mode)
{
    if (m_mode == mode) return;
    m_mode = mode;
    rebuild();
}

void PlotArea::clearLayout()
{
    // 先摘掉 splitter 再析构，避免 QLayout 重复删除子控件
    if (m_splitter) {
        layout()->removeWidget(m_splitter);
        delete m_splitter;
        m_splitter = nullptr;
    }
    m_widgets.clear();
    m_activeWidget = nullptr;
    m_expanded = nullptr;
}

void PlotArea::rebuild()
{
    const int activeIndex = indexOf(m_activeWidget);
    if (m_activeWidget) m_defaultChannelMask = m_activeWidget->channelMask();
    for (int i = 0; i < m_widgets.size(); ++i) {
        const auto *w = m_widgets.at(i);
        m_screenStates[i] = {w->channelMask(), w->timeScaleMs(), w->verticalScale(),
                            w->timeOffsetMs(), w->verticalOffsetV(), w->cursorMode(),
                            {{w->cursorRatioX(1), w->cursorRatioX(2)}},
                            {{w->cursorRatioY(1), w->cursorRatioY(2)}},
                            w->cursorState()};
    }

    // 通知外部：旧 Widget 即将销毁，面板必须先解除绑定
    emit widgetsAboutToBeDestroyed();
    clearLayout();

    switch (m_mode) {
    case Single:
        m_splitter = new QSplitter(Qt::Horizontal, this);
        m_splitter->addWidget(makeWidget());
        break;

    case Horizontal:
        m_splitter = new QSplitter(Qt::Horizontal, this);
        m_splitter->addWidget(makeWidget());
        m_splitter->addWidget(makeWidget());
        break;

    case Vertical:
        m_splitter = new QSplitter(Qt::Vertical, this);
        m_splitter->addWidget(makeWidget());
        m_splitter->addWidget(makeWidget());
        break;

    case TripleVertical:
        m_splitter = new QSplitter(Qt::Vertical, this);
        m_splitter->addWidget(makeWidget());
        m_splitter->addWidget(makeWidget());
        m_splitter->addWidget(makeWidget());
        break;

    case Quad: {
        // 外部分上下，内部各左右
        auto *outer  = new QSplitter(Qt::Vertical, this);
        auto *top    = new QSplitter(Qt::Horizontal);
        auto *bottom = new QSplitter(Qt::Horizontal);
        top->addWidget(makeWidget());
        top->addWidget(makeWidget());
        bottom->addWidget(makeWidget());
        bottom->addWidget(makeWidget());
        outer->addWidget(top);
        outer->addWidget(bottom);
        m_splitter = outer;
        break;
    }
    }

    m_splitter->setChildrenCollapsible(false);
    layout()->addWidget(m_splitter);

    // 均分初始比例
    const int count = m_widgets.size();
    if (count > 1) {
        QList<int> sizes;
        for (int i = 0; i < count; ++i) sizes << 100;
        m_splitter->setSizes(sizes);
    }

    if (!m_widgets.isEmpty()) {
        onWidgetActivated(m_widgets.at(qBound(0, activeIndex, m_widgets.size() - 1)));
    }
}

WaveformWidget *PlotArea::makeWidget()
{
    const int index = m_widgets.size();
    if (index == m_screenStates.size())
        m_screenStates.append({m_defaultChannelMask, m_timeScaleMs, m_voltPerDiv,
                               m_timeOffsetMs, m_voltageOffsetV, m_cursorMode,
                               {{-1, -1}}, {{0.33, -0.33}}, m_cursorState});
    const auto state = m_screenStates.at(index);
    auto *w = new WaveformWidget(m_model, this);
    w->setScreenNumber(index + 1);
    w->setView(state.timeScale, state.verticalScale, state.timeOffset, state.verticalOffset);
    w->setChannelMask(state.mask);
    w->setChannelLabelMode(m_channelLabelMode);
    w->setTriggerLevel(m_trigLevelV);      // 【新增】继承电平
    CursorWorkspaceState cs = state.cursorState;
    cs.normalize();
    const int activeIdx = qBound(0, cs.activeGroup, cs.groups.size() - 1);
    if (state.cursorMode != WaveformWidget::CursorOff && cs.groups[activeIdx].mode == 0) {
        cs.groups[activeIdx].mode = int(state.cursorMode);
        cs.groups[activeIdx].enabled = true;
    }
    w->setCursorState(cs);
    connect(w, &WaveformWidget::activated, this, &PlotArea::onWidgetActivated);
    connect(w, &WaveformWidget::titleDoubleClicked, this, &PlotArea::toggleExpanded);
    connect(w, &WaveformWidget::channelLabelModeChanged, this, &PlotArea::applyChannelLabelMode);
    connect(w, &WaveformWidget::userHorizontalPanFinished, this, [this, w]() {
        if (w == m_activeWidget) emit activeHorizontalPanFinished(w);
    });
    connect(w, &WaveformWidget::viewChanged, this,
            [this, w](double timeScaleMs, double voltPerDiv,
                      double timeOffsetMs, double voltageOffsetV) {
        if (w != m_activeWidget) return;
        m_timeScaleMs = timeScaleMs;
        m_voltPerDiv = voltPerDiv;
        m_timeOffsetMs = timeOffsetMs;
        m_voltageOffsetV = voltageOffsetV;
        emit activeViewChanged(w, timeScaleMs, voltPerDiv, timeOffsetMs, voltageOffsetV);
    });
    m_widgets.append(w);
    return w;
}

void PlotArea::toggleExpanded(WaveformWidget *widget)
{
    if (m_widgets.size() < 2) return;
    m_expanded = m_expanded ? nullptr : widget;
    for (auto *w : m_widgets) w->setVisible(!m_expanded || m_expanded == w);
    for (auto *splitter : m_splitter->findChildren<QSplitter *>()) {
        bool visible = false;
        for (auto *w : m_widgets)
            visible |= splitter->isAncestorOf(w) && !w->isHidden();
        splitter->setVisible(visible);
    }
    onWidgetActivated(widget);
}

void PlotArea::onWidgetActivated(WaveformWidget *widget)
{
    if (!widget || widget == m_activeWidget) return;
    m_activeWidget = widget;
    for (WaveformWidget *w : m_widgets)
        if (w) w->setActive(w == widget);
    emit activeChanged(widget);
}

// ============================================================================
// 批量设置
// ============================================================================
void PlotArea::applyTimeScale(double ms)
{
    m_timeScaleMs = ms;
    for (WaveformWidget *w : m_widgets) w->setTimeScaleMs(ms);
}

void PlotArea::applyVerticalScale(double v)
{
    m_voltPerDiv = v;
    for (WaveformWidget *w : m_widgets) w->setVerticalScale(v);
}

void PlotArea::applyView(double timeScaleMs, double voltPerDiv,
                         double timeOffsetMs, double voltageOffsetV)
{
    m_timeScaleMs = timeScaleMs;
    m_voltPerDiv = voltPerDiv;
    m_timeOffsetMs = timeOffsetMs;
    m_voltageOffsetV = voltageOffsetV;
    for (WaveformWidget *w : m_widgets)
        if (w) w->setView(timeScaleMs, voltPerDiv, timeOffsetMs, voltageOffsetV);
}

void PlotArea::applyTimeView(double timeScaleMs, double timeOffsetMs)
{
    for (auto *w : m_widgets)
        if (w != m_activeWidget)
            w->setView(timeScaleMs, w->verticalScale(), timeOffsetMs, w->verticalOffsetV());
}

void PlotArea::applyCursorMode(WaveformWidget::CursorMode m)
{
    m_cursorMode = m;
    m_cursorState.normalize();
    const int idx = qBound(0, m_cursorState.activeGroup, m_cursorState.groups.size() - 1);
    m_cursorState.groups[idx].mode = static_cast<int>(m);
    m_cursorState.groups[idx].enabled = (m != WaveformWidget::CursorOff);
    for (WaveformWidget *w : m_widgets) w->setCursorMode(m);
}

void PlotArea::applyCursorState(const CursorWorkspaceState &state, WaveformWidget *exclude)
{
    m_cursorState = state;
    m_cursorState.normalize();
    const int idx = qBound(0, m_cursorState.activeGroup, m_cursorState.groups.size() - 1);
    m_cursorMode = static_cast<WaveformWidget::CursorMode>(m_cursorState.groups.at(idx).mode);
    for (WaveformWidget *w : m_widgets) {
        if (w && w != exclude) w->setCursorState(m_cursorState);
    }
}

// 回放选择适用于该回放页的全部屏幕。
void PlotArea::applyChannelMask(quint32 mask)
{
    m_defaultChannelMask = mask;
    for (auto &state : m_screenStates) state.mask = mask;
    for (WaveformWidget *w : m_widgets) w->setChannelMask(mask);
}

quint32 PlotArea::combinedChannelMask() const
{
    quint32 mask = 0;
    for (const WaveformWidget *w : m_widgets) mask |= w->channelMask();
    return mask;
}

void PlotArea::applyChannelLabelMode(WaveformWidget::ChannelLabelMode mode)
{
    const bool changed = (m_channelLabelMode != mode);
    m_channelLabelMode = mode;
    for (WaveformWidget *w : m_widgets) {
        if (w && w->channelLabelMode() != mode)
            w->setChannelLabelMode(mode);
    }
    if (changed)
        emit channelLabelModeChanged(mode);
}

// 【新增】触发电平批量跟随
void PlotArea::applyTriggerLevel(double v)
{
    m_trigLevelV = v;
    for (WaveformWidget *w : m_widgets)
        if (w) w->setTriggerLevel(v);
}

// ============================================================================
// 【新增】全局坐标命中测试
//   把窗口级全局坐标逐屏映射到"绘图区归一化比例"，用于"所有屏"模式下
//   把源屏的操作位置按屏幕相对位置复制到其它屏：
//     —— 先在源屏拿到 ratio（0~1 / -1~1）
//     —— MainWindow 再把同一 ratio 通过 setCursorRatioX/Y 落到其它屏
//   本函数供"点击穿透定位"场景使用（例如跨屏拖动时光标越过屏边界）。
// ============================================================================
WaveformWidget *PlotArea::widgetAtGlobal(const QPoint &globalPos,
                                         double *outRatioX,
                                         double *outRatioY) const
{
    for (WaveformWidget *w : m_widgets) {
        if (!w || !w->isVisible()) continue;
        const QPoint local = w->mapFromGlobal(globalPos);
        if (!w->rect().contains(local)) continue;

        // 落在控件内再判断是否在绘图区（含边距）内
        const QMargins pm = WaveformWidget::plotMargins();
        const QRect pr = w->rect().adjusted(pm.left(), pm.top(), -pm.right(), -pm.bottom());
        if (!pr.contains(local)) {
            if (outRatioX) *outRatioX = -1.0;
            if (outRatioY) *outRatioY = -1.0;
            return w;   // 命中屏但不在绘图区：返回屏，比例无效
        }
        if (outRatioX) *outRatioX = double(local.x() - pr.left()) / double(pr.width());
        if (outRatioY) *outRatioY = double(pr.center().y() - local.y()) / (double(pr.height()) / 2.0);
        return w;
    }
    return nullptr;
}
