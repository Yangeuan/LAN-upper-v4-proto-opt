#ifndef PLOTAREA_H
#define PLOTAREA_H

#include "waveformwidget.h"
#include <QVector>
#include <QWidget>
#include <array>

class QSplitter;
class WaveformModel;

// ============================================================================
// 多屏绘图容器：单屏 / 左右双屏 / 上下双屏 / 上下三屏 / 四宫格
//   内部用 QSplitter 支持拖拽调整各屏比例
//
// 【本次新增（需求②③）】
//   1) widgetAt(index) / indexOf(w) / count() —— 供 MainWindow 按序号遍历、
//      以及"所有屏"模式下定位"源屏是第几屏"。
//   2) widgetAtGlobal(const QPoint&) —— 把窗口全局坐标映射到某一屏的
//      绘图区归一化比例，实现"跨屏跟随按整界面相对位置"的核心。
//   3) 每个屏保留自己的显示通道，回放可统一更新通道掩码。
//   4) 记录每屏最后的光标比例，便于新屏加入时继承。
// ============================================================================
class PlotArea : public QWidget
{
    Q_OBJECT
public:
    enum Mode { Single = 0, Horizontal, Vertical, TripleVertical, Quad };

    explicit PlotArea(WaveformModel *model, QWidget *parent = nullptr);

    void setMode(Mode mode);
    Mode mode() const { return m_mode; }

    WaveformWidget *activeWidget() const { return m_activeWidget; }
    QVector<WaveformWidget *> widgets() const { return m_widgets; }

    // 【新增】按索引访问 / 反查索引 / 屏数
    int  count() const { return m_widgets.size(); }
    WaveformWidget *widgetAt(int i) const {
        return (i >= 0 && i < m_widgets.size()) ? m_widgets.at(i) : nullptr;
    }
    int  indexOf(const WaveformWidget *w) const { return m_widgets.indexOf(const_cast<WaveformWidget*>(w)); }
    double savedTimeOffset(int i) const { return m_screenStates.at(i).timeOffset; }

    // 把时基、档位、光标或电平推给本区所有屏
    void applyTimeScale(double ms);
    void applyVerticalScale(double v);
    void applyView(double timeScaleMs, double voltPerDiv,
                   double timeOffsetMs, double voltageOffsetV);
    void applyTimeView(double timeScaleMs, double timeOffsetMs);
    void applyCursorMode(WaveformWidget::CursorMode m);
    void applyCursorState(const CursorWorkspaceState &state, WaveformWidget *exclude = nullptr);
    void applyChannelMask(quint32 mask);
    quint32 combinedChannelMask() const;
    void applyChannelLabelMode(WaveformWidget::ChannelLabelMode mode);
    WaveformWidget::ChannelLabelMode channelLabelMode() const { return m_channelLabelMode; }
    void applyTriggerLevel(double v);             // 【新增】触发电平批量跟随

    // 【新增】全局坐标命中测试：
    //   返回该全局点落在哪一屏的"绘图区"内；若命中，通过 outRatioX/outRatioY
    //   回传该点在这一屏绘图区中的归一化位置（X:0~1，Y:-1~1，相对中线）。
    //   未命中任何屏绘图区时返回 nullptr。
    WaveformWidget *widgetAtGlobal(const QPoint &globalPos,
                                   double *outRatioX = nullptr,
                                   double *outRatioY = nullptr) const;

signals:
    void activeChanged(WaveformWidget *widget);
    void activeViewChanged(WaveformWidget *widget, double timeScaleMs,
                           double voltPerDiv, double timeOffsetMs, double voltageOffsetV);
    void activeHorizontalPanFinished(WaveformWidget *widget);
    void channelLabelModeChanged(WaveformWidget::ChannelLabelMode mode);
    void widgetsAboutToBeDestroyed();

private slots:
    void onWidgetActivated(WaveformWidget *widget);

private:
    void rebuild();
    WaveformWidget *makeWidget();
    void clearLayout();
    void toggleExpanded(WaveformWidget *widget);

    struct ScreenState {
        quint32 mask;
        double timeScale, verticalScale, timeOffset, verticalOffset;
        WaveformWidget::CursorMode cursorMode;
        std::array<double, 2> x, y;
        CursorWorkspaceState cursorState;
    };

    WaveformModel *m_model;
    Mode m_mode;
    QSplitter *m_splitter;
    QVector<WaveformWidget *> m_widgets;
    WaveformWidget *m_activeWidget;

    // 重建后需要延续的设置（分屏切换后原先的调整不丢）
    double m_timeScaleMs;
    double m_voltPerDiv;
    double m_timeOffsetMs = 0.0;
    double m_voltageOffsetV = 0.0;
    WaveformWidget::CursorMode m_cursorMode;
    CursorWorkspaceState m_cursorState = CursorWorkspaceState::makeDefault();
    QVector<ScreenState> m_screenStates;
    WaveformWidget *m_expanded = nullptr;
    quint32 m_defaultChannelMask = 1u;     // 初始只显示 CH0
    WaveformWidget::ChannelLabelMode m_channelLabelMode = WaveformWidget::ChannelLabelBoth;
    double  m_trigLevelV  = 0.0;           // 【新增】记住电平，新建屏继承
};

#endif // PLOTAREA_H
