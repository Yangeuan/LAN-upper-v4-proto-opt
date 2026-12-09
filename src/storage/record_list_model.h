#ifndef RECORD_LIST_MODEL_H
#define RECORD_LIST_MODEL_H

#include "smb_record_reader.h"

#include <QAbstractListModel>
#include <QHash>
#include <QStyledItemDelegate>
#include <QVector>

class RecordListModel : public QAbstractListModel
{
    Q_OBJECT
public:
    enum FilterType {
        FilterAll = 0,
        FilterTriggerRun = 1,
        FilterSingleShot = 2,
        FilterContinuous = 3,
        FilterAnomaly = 4,
        FilterCount = 5
    };

    enum SortOrder {
        SortNewest = 0,
        SortOldest = 1,
        SortMostRounds = 2
    };

    enum Roles {
        IsDateHeaderRole = Qt::UserRole + 1,
        RecordIndexRole,
        DateTitleRole,
        DateCountRole,
        LoadedScreenRole,
        RoundCountOverrideRole
    };

    explicit RecordListModel(QObject *parent = nullptr);

    void setRecords(const QVector<SmbRecordInfo> &records);
    void setFilterType(FilterType type);
    void setSearchText(const QString &text);
    void setSortOrder(SortOrder order);
    void setLoadedScreens(const QHash<QString, int> &dirToScreenNumber);
    void setRoundCountOverride(const QString &directory, int roundCount);
    void updateRecordChannelNames(const QString &directory, const std::array<QString, 32> &names);
    void refreshDisplayTimeZone();

    FilterType filterType() const { return m_filterType; }
    SortOrder sortOrder() const { return m_sortOrder; }
    int filterBadgeCount(FilterType type) const;
    int totalRecordCount() const { return m_records.size(); }
    int visibleRecordCount() const { return m_visibleRecordCount; }

    const SmbRecordInfo *recordAt(const QModelIndex &index) const;
    int recordIndexAt(const QModelIndex &index) const;
    QModelIndex indexForRecordDirectory(const QString &directory) const;
    QModelIndex firstRecordIndex() const;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;

    static bool isAnomalyRecord(const SmbRecordInfo &info);

private:
    struct RowEntry {
        bool isHeader = false;
        int recordIndex = -1;
        QString dateTitle;
        int dateCount = 0;
    };

    void rebuildRows();

    QVector<SmbRecordInfo> m_records;
    QVector<RowEntry> m_rows;
    QHash<QString, int> m_loadedScreens;
    QHash<QString, int> m_roundCountOverrides;
    FilterType m_filterType = FilterAll;
    SortOrder m_sortOrder = SortNewest;
    QString m_searchText;
    int m_filterCounts[FilterCount]{};
    int m_visibleRecordCount = 0;
};

class RecordCardDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit RecordCardDelegate(const RecordListModel *model, QObject *parent = nullptr);

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    const RecordListModel *m_model = nullptr;
};

#endif // RECORD_LIST_MODEL_H
