#ifndef ROUND_TABLE_MODEL_H
#define ROUND_TABLE_MODEL_H

#include "smb_record_reader.h"

#include <QAbstractTableModel>
#include <QStyledItemDelegate>
#include <QVector>
#include <memory>

class RoundTableModel : public QAbstractTableModel
{
    Q_OBJECT
public:
    enum EventFilter {
        EventAll = 0,
        EventEdge = 1,
        EventAuto = 2,
        EventForced = 3,
        EventFilterCount = 4
    };

    enum Column {
        ColRound = 0,
        ColTime = 1,
        ColDelta = 2,
        ColEvent = 3,
        ColumnCount = 4
    };

    enum Roles {
        RoundNumberRole = Qt::UserRole + 1,
        TriggerEventRole,
        IsActiveRoundRole,
        MetaValidRole
    };

    explicit RoundTableModel(QObject *parent = nullptr);

    void setRecordContext(const SmbRecordInfo &info,
                          const std::shared_ptr<const QVector<SmbRoundMeta>> &rounds,
                          bool allMetadataLoaded);
    void notifyRoundUpdated(quint32 round);
    void clear();
    void setEventFilter(EventFilter filter);
    void setActiveRound(quint32 round);
    void refreshDisplayTimeZone();

    EventFilter eventFilter() const { return m_filter; }
    quint32 activeRound() const { return m_activeRound; }
    int totalRoundCount() const { return m_rounds ? m_rounds->size() : 0; }
    int eventCount(EventFilter filter) const;
    bool allMetadataLoaded() const { return m_allMetaLoaded; }

    quint32 roundAtRow(int row) const;
    int rowForRound(quint32 round) const;
    const SmbRoundMeta *metaAtRow(int row) const;
    // 支持输入轮号 ("3500" / "#3500") 或时间前缀 ("14:25:10" / "14:25") 快速定位
    int findRowByQuery(const QString &query) const;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

private:
    void rebuildVisibleIndices();

    SmbRecordInfo m_info;
    std::shared_ptr<const QVector<SmbRoundMeta>> m_rounds;
    QVector<int> m_visibleIndices;
    EventFilter m_filter = EventAll;
    quint32 m_activeRound = 0;
    bool m_allMetaLoaded = false;
    int m_counts[EventFilterCount]{};
};

class RoundEventBadgeDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit RoundEventBadgeDelegate(QObject *parent = nullptr);

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
};

#endif // ROUND_TABLE_MODEL_H
