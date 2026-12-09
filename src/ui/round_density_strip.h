#ifndef ROUND_DENSITY_STRIP_H
#define ROUND_DENSITY_STRIP_H

#include "smb_record_reader.h"

#include <QVector>
#include <QWidget>
#include <memory>

class RoundDensityStrip : public QWidget
{
    Q_OBJECT
public:
    enum AxisMode {
        ByTime = 0,
        ByIndex = 1
    };

    explicit RoundDensityStrip(QWidget *parent = nullptr);

    void setRounds(const SmbRecordInfo &info,
                   const std::shared_ptr<const QVector<SmbRoundMeta>> &rounds,
                   quint64 version,
                   quint32 currentRound);
    void setCurrentRound(quint32 round);
    void setAxisMode(AxisMode mode);
    AxisMode axisMode() const { return m_axisMode; }
    void clear();

signals:
    void roundSelected(quint32 round);

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;

private:
    struct Bucket {
        int count = 0;
        int edgeCount = 0;
        int autoCount = 0;
        int forcedCount = 0;
        int firstIdx = -1;
    };

    void rebuildBuckets();
    int roundIndexForX(int x) const;
    double xForRoundIndex(int idx) const;
    bool effectiveByTime() const;

    SmbRecordInfo m_info;
    std::shared_ptr<const QVector<SmbRoundMeta>> m_rounds;
    quint64 m_roundsVersion = 0;
    quint32 m_currentRound = 0;
    AxisMode m_axisMode = ByTime;

    bool m_hasTimeRange = false;
    qint64 m_firstEpochNs = -1;
    qint64 m_lastEpochNs = -1;
    int m_maxBucketCount = 1;
    int m_bucketWidth = 0;
    QVector<Bucket> m_buckets;

    bool m_dragging = false;
    bool m_hovering = false;
    int m_hoverX = 0;
};

#endif // ROUND_DENSITY_STRIP_H
