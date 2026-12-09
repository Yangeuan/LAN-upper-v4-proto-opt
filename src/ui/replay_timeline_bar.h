#ifndef REPLAY_TIMELINE_BAR_H
#define REPLAY_TIMELINE_BAR_H

#include "smb_record_reader.h"

#include <QFrame>
#include <QTimer>
#include <QVector>
#include <memory>

class QCheckBox;
class QComboBox;
class QLabel;
class QPushButton;
class QSpinBox;
class RoundDensityStrip;

class ReplayTimelineBar : public QFrame
{
    Q_OBJECT
public:
    struct TimelineState {
        bool active = false;
        double durationMs = 0.0;            // 记录总时长 (ms)
        double windowMs = 0.0;              // 当前视窗宽度 (ms)
        double viewStartFromStartMs = 0.0;  // 视窗左边缘相对记录起点的偏移 (ms)
        bool hasTrigger = false;
        double triggerFromStartMs = 0.0;    // T0 触发点相对记录起点的偏移 (ms)
        bool absoluteTime = false;
        qint64 baseUtcEpochNs = -1;         // tAxis == 0 对应的 UTC epoch ns
    };

    struct RoundNavState {
        bool active = false;
        quint64 recordId = 0;
        SmbRecordInfo recordInfo;
        quint32 currentRound = 0;
        std::shared_ptr<const QVector<SmbRoundMeta>> rounds; // 已加载的轮次元数据（按 round 升序，零拷贝共享）
        quint64 roundsVersion = 0;
        bool allMetadataLoaded = false;
        SmbRoundMeta currentRoundMeta;      // 当前已打开轮次的精确元数据
        int fallbackTotalRounds = 0;        // 元数据未就绪时的总轮次数
        bool loading = false;
        bool cacheHit = false;
    };

    explicit ReplayTimelineBar(QWidget *parent = nullptr);

    void setTimelineState(const TimelineState &state);
    void setRoundNavState(const RoundNavState &state);
    void refreshDisplayTimeZone();
    void clear();
    void stopAutoPlay();
    bool isAutoPlaying() const { return m_playTimer.isActive(); }

    bool onlyEdgeFilter() const;
    void setOnlyEdgeFilter(bool enabled);

    // 测试与时间格式化辅助接口
    static QString formatRelativeMs(double ms, double spanHintMs, bool showPlusSign = false);
    static QString formatAbsoluteUtcNs(qint64 utcNs, double spanHintMs);
    static QString formatDeltaNs(qint64 deltaNs);
    static QString formatEventTag(int triggerEvent);

    QLabel *windowRangeLabel() const { return m_windowRangeLbl; }
    QLabel *hoverTimeLabel() const { return m_hoverTimeLbl; }
    QLabel *roundMetaLabel() const { return m_roundMetaLbl; }
    QPushButton *prevRoundButton() const { return m_prevRoundBtn; }
    QPushButton *nextRoundButton() const { return m_nextRoundBtn; }
    QPushButton *playButton() const { return m_playBtn; }
    QSpinBox *roundSpinBox() const { return m_roundSpin; }
    QCheckBox *onlyEdgeCheckBox() const { return m_onlyEdgeCheck; }
    QWidget *timelineTrackWidget() const;
    QWidget *roundNavStrip() const { return m_roundStrip; }
    RoundDensityStrip *densityStrip() const { return m_densityStrip; }

signals:
    void viewStartRequested(double startFromStartMs);
    void fitFullRequested();
    void roundRequested(quint32 round);
    void onlyEdgeFilterChanged(bool onlyEdge);

private:
    class TrackWidget;

    void refreshTimelineLabels();
    void refreshRoundNavUi();
    void stepViewByFraction(double fraction);
    bool jumpRelativeRound(int direction);
    void jumpToEdgeRound(bool toEnd);
    void updatePlayTimerInterval();
    QString formatAxisTime(double posFromStartMs) const;
    int findRoundIndex(quint32 round) const;
    bool matchesRoundFilter(const SmbRoundMeta &meta) const;

    TimelineState m_state;
    RoundNavState m_roundState;
    const QVector<SmbRoundMeta> *m_cachedRoundsPtr = nullptr;
    quint64 m_cachedRoundsVersion = 0;
    int m_cachedEdgeCount = -1;

    // Row A: 多轮触发导航条（仅 trigger_run 时显示）
    QFrame *m_roundStrip = nullptr;
    QPushButton *m_firstRoundBtn = nullptr;
    QPushButton *m_prevRoundBtn = nullptr;
    QSpinBox *m_roundSpin = nullptr;
    QLabel *m_roundTotalLbl = nullptr;
    QPushButton *m_nextRoundBtn = nullptr;
    QPushButton *m_lastRoundBtn = nullptr;
    QPushButton *m_playBtn = nullptr;
    QComboBox *m_playSpeedCombo = nullptr;
    QTimer m_playTimer;
    QCheckBox *m_onlyEdgeCheck = nullptr;
    QLabel *m_roundEventPill = nullptr;
    QLabel *m_roundMetaLbl = nullptr;

    // Row A2: 轮次密度总览时间轴
    QFrame *m_densityRow = nullptr;
    QPushButton *m_densityByTimeBtn = nullptr;
    QPushButton *m_densityByIdxBtn = nullptr;
    RoundDensityStrip *m_densityStrip = nullptr;

    // Row B: 全宽大号时间进度条
    QPushButton *m_jumpStartBtn = nullptr;
    QPushButton *m_stepLeftBtn = nullptr;
    QPushButton *m_stepRightBtn = nullptr;
    QPushButton *m_jumpEndBtn = nullptr;
    QPushButton *m_fitFullBtn = nullptr;
    QLabel *m_windowRangeLbl = nullptr;
    QLabel *m_hoverTimeLbl = nullptr;
    TrackWidget *m_track = nullptr;
};

#endif // REPLAY_TIMELINE_BAR_H
