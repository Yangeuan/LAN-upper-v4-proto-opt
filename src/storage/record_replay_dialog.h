#ifndef RECORD_REPLAY_DIALOG_H
#define RECORD_REPLAY_DIALOG_H

#include "record_list_model.h"
#include "round_table_model.h"
#include "scope_cursor.h"
#include "smb_record_reader.h"

#include <QFutureWatcher>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QWidget>
#include <array>
#include <atomic>
#include <functional>
#include <memory>

class QComboBox;
class QFrame;
class QLabel;
class QLineEdit;
class QListView;
class QMenu;
class QProgressBar;
class QProgressDialog;
class QPushButton;
class QSplitter;
class QStackedWidget;
class QTableView;
class QToolButton;
class ReplayTimelineBar;
class ScopeDeviceBackend;
class WaveformWidget;
class PlotArea;

class RecordReplayPanel : public QWidget
{
    Q_OBJECT
public:
    explicit RecordReplayPanel(QWidget *parent = nullptr);
    ~RecordReplayPanel() override;

    QWidget *screenHeaderBar() const { return m_screenHeaderBar; }

    void bindPlot(WaveformWidget *plot);
    void bindArea(PlotArea *area);
    void bindTimelineBar(ReplayTimelineBar *bar);
    void openRoundForActiveScreen(quint32 round);
    void setFftSamplePoints(int points);
    void setMeasurementRange(int range);
    void setMeasurementCursors(const CursorRef &startRef, const CursorRef &endRef);
    SmbChannelMeasurement channelMeasurement(int ch) const;
    void bindDevice(ScopeDeviceBackend *comm);
    void setLiveChannelNameProvider(std::function<std::array<QString, 32>()> provider);
    void setAvailableShares(const QVector<SmbShareEntry> &shares);
    void openRoot(const QString &root, bool autoOpenSingle = false, quint32 autoRound = 0);
    void closeRecord();
    void editActiveRecordChannelNames();
    void applyLiveChannelNamesToActiveRecord();
    void exportSelectedCapture();
    void exportSelection();
    void exportSelectionCsv();
    void exportSelectionTdms();
    QPushButton *relativeTimeButton() const { return m_relTimeBtn; }
    QPushButton *absoluteTimeButton() const { return m_absTimeBtn; }
    bool isAbsoluteTimeMode() const;
    void setAbsoluteTimeMode(bool enabled);
    void refreshDisplayTimeZone();
    std::shared_ptr<const SmbReplayRecording> activeReplayRecord() const;
    bool jumpToRecordPoint(int ch, quint64 sampleIndex, double windowMs);

    // 查询与自动化验证辅助接口
    bool hasLoadedRecords() const { return !m_records.isEmpty(); }
    QListView *recordListView() const { return m_recordView; }
    QTableView *roundTableView() const { return m_roundTable; }
    RecordListModel *recordModel() const { return m_recordModel; }
    RoundTableModel *roundModel() const { return m_roundModel; }
    QPushButton *deleteButton() const { return m_delete; }
    QPushButton *downloadButton() const { return m_download; }
    QPushButton *continuityCheckButton() const { return m_continuityBtn; }
    QPushButton *headerChannelNamesButton() const { return m_hdrChannelNamesBtn; }
    QToolButton *sharePickerButton() const { return m_sharePicker; }
    QProgressBar *downloadProgressBar() const { return m_downloadProgress; }
    QLabel *recordStatusLabel() const { return m_recordStatus; }
    QLabel *windowStatusLabel() const { return m_windowStatus; }
    QLabel *storageSummaryLabel() const { return m_storageLabel; }
    QPushButton *filterButton(int idx) const;
    QLineEdit *searchEdit() const { return m_searchEdit; }
    QComboBox *roundEventFilterCombo() const { return m_roundEventFilter; }
    void startDownloadToDirectory(const QVector<SmbRecordInfo> &records, const QString &destRoot);
    bool isDownloadRunning() const { return m_downloadPending; }
    void cancelDownload();

signals:
    void absoluteTimeModeChanged(bool enabled, qint64 baseUtcEpochNs);
    void returnToAcquisition();
    void exportStatus(const QString &message);
    void measurementChanged();
    void storageInfoChanged();
    void activePlotConfigured();
    void windowDataUpdated();
    void downloadFinished(const SmbDownloadResult &result);
    void remoteSourceRequested(bool http);
    void shareRootSelected(const QString &uncPath);
    void requestScanShares();
    void continuityCheckRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void buildScreenHeaderBar();
    void updateScreenHeaderBar();
    void rebuildShareMenu();
    void updateSourceButtonLabel();
    void addRecentDirectory(const QString &dir);
    void refreshRecords();
    void refreshStorageInfo();
    void updateStorageLabel(const SmbStorageInfo &info);
    void populateRecords();
    void updateFilterChipTexts();
    void updateRoundFilterChipTexts();
    const SmbRecordInfo *currentSelectedRecord() const;
    QVector<const SmbRecordInfo *> selectedDeletableRecords() const;
    QVector<SmbRecordInfo> selectedDownloadableRecords() const;
    void onRecordSelectionChanged();
    void showContextPaneForRecord(const SmbRecordInfo *info);
    void populateDetailCard(const SmbRecordInfo &info);
    void showRecordContextMenu(const QPoint &pos);
    void editChannelNamesForRecord(const SmbRecordInfo &info);
    void applyLiveChannelNamesToRecord(const SmbRecordInfo &info);
    void applyChannelNamesToRecord(const SmbRecordInfo &info, const std::array<QString, 32> &names);
    void ensureRoundMetasLoaded(const SmbRecordInfo &info);
    void startBackgroundFallbackIndex(const SmbRecordInfo &info);
    void mergeSingleRoundMeta(const QString &dir, const SmbRoundMeta &meta);
    void cancelRoundMetaTasks();
    void scheduleRoundPrefetch(const SmbRecordInfo &info, quint32 centerRound, quint32 mask);
    void cancelRoundPrefetch();
    void syncTimelineBar();
    void syncLoadedRecordBadges();
    void openRecordDirect(const SmbRecordInfo &info, quint32 round);
    void openSelectedRecord();
    void loadRecording();
    void updateRecordActions();
    void deleteSelectedRecords();
    void startNextDelete();
    void finishDeleteQueue(const QString &abortMessage = {});
    void downloadSelectedRecords();
    void showRecording();
    void updateActiveScreen();
    void syncRecordSelection();
    void configurePlot(int index, bool resetView);
    void onPlotCursorChanged();
    void updateWindowRequest();
    void loadWindow();
    void updateWindowStatus();
    void loadMeasurements();

    struct DeleteTarget {
        quint64 id = 0;
        QString directory;
    };

    // 外部挂接的波形区顶部抬头条（放在 m_replayPlotArea 正上方）
    QFrame *m_screenHeaderBar = nullptr;
    QLabel *m_hdrScreenPill = nullptr;
    QLabel *m_hdrTitleLbl = nullptr;
    QLabel *m_hdrEventPill = nullptr;
    QLabel *m_hdrMetaLbl = nullptr;
    QLabel *m_hdrIntegrityPill = nullptr;
    QLabel *m_hdrTimeSrcLbl = nullptr;
    QPushButton *m_hdrChannelNamesBtn = nullptr;
    QPushButton *m_relTimeBtn = nullptr;
    QPushButton *m_absTimeBtn = nullptr;

    // 左侧面板：1. 统一来源条 + 磁盘进度条
    QLineEdit *m_root = nullptr; // 内部状态保持（隐藏）
    QComboBox *m_sourceMode = nullptr;
    QLineEdit *m_httpAddress = nullptr;
    QToolButton *m_sharePicker = nullptr;
    QMenu *m_shareMenu = nullptr;
    QVector<SmbShareEntry> m_availableShares;
    QStringList m_recentDirs;
    QPushButton *m_browse = nullptr;
    QPushButton *m_refresh = nullptr;
    QProgressBar *m_storageBar = nullptr;
    QLabel *m_storageLabel = nullptr;

    // 左侧面板：2. 搜索 + 排序 + 5 枚带计数筛选胶囊
    QLineEdit *m_searchEdit = nullptr;
    QComboBox *m_sortCombo = nullptr;
    QPushButton *m_typeFilterBtns[RecordListModel::FilterCount]{};

    // 左侧面板：3. 上下可拖 QSplitter（卡片记录库 / 虚拟轮次表或记录详情卡）
    QSplitter *m_splitter = nullptr;
    RecordListModel *m_recordModel = nullptr;
    QListView *m_recordView = nullptr;

    QStackedWidget *m_contextStack = nullptr;
    // Context Page 0: 虚拟轮次浏览器
    QWidget *m_roundBrowserPane = nullptr;
    QLabel *m_roundPaneTitle = nullptr;
    QProgressBar *m_indexProgressBar = nullptr;
    QPushButton *m_roundEventBtns[RoundTableModel::EventFilterCount]{};
    QComboBox *m_roundEventFilter = nullptr; // 隐藏同步组合框（保持接口兼容）
    QLineEdit *m_roundJumpEdit = nullptr;
    RoundTableModel *m_roundModel = nullptr;
    QTableView *m_roundTable = nullptr;
    QTimer m_roundDebounceTimer;
    quint32 m_debouncedRound = 0;
    QString m_debouncedDir;

    // Context Page 1: 单次/连续记录详情卡
    QWidget *m_detailCardPane = nullptr;
    QLabel *m_detailTitleLbl = nullptr;
    QLabel *m_detailIntegrityLbl = nullptr;
    QLabel *m_detailBodyLbl = nullptr;
    QPushButton *m_continuityBtn = nullptr;
    QPushButton *m_detailChannelNamesBtn = nullptr;

    // Context Page 2: 空态
    QLabel *m_contextEmptyLbl = nullptr;

    // 左侧面板：4. 固定底部操作栏 + 隐藏兼容状态标签
    QProgressBar *m_downloadProgress = nullptr;
    QPushButton *m_open = nullptr;
    QPushButton *m_download = nullptr;
    QPushButton *m_delete = nullptr;
    QToolButton *m_moreBtn = nullptr;
    QMenu *m_moreMenu = nullptr;
    QAction *m_actExportCsv = nullptr;
    QAction *m_actExportTdms = nullptr;
    QAction *m_actExportBin = nullptr;
    QAction *m_actEditChannelNames = nullptr;
    QAction *m_actApplyLiveChannelNames = nullptr;
    QAction *m_actContinuity = nullptr;
    QAction *m_actOpenDownloaded = nullptr;
    QLabel *m_recordStatus = nullptr;
    QLabel *m_windowStatus = nullptr;

    QPointer<WaveformWidget> m_waveform;
    QPointer<PlotArea> m_area;
    QPointer<ReplayTimelineBar> m_timelineBar;
    QPointer<ScopeDeviceBackend> m_comm;
    std::function<std::array<QString, 32>()> m_liveChannelNameProvider;

    struct RoundCacheEntry {
        std::shared_ptr<QVector<SmbRoundMeta>> rounds;
        bool fromIndexFile = false;
        bool allMetadataLoaded = false;
        quint64 version = 0;
    };
    QHash<QString, RoundCacheEntry> m_roundMetaCache;
    QSet<QString> m_roundMetaLoading;
    QSet<QString> m_fallbackIndexing;
    std::shared_ptr<std::atomic_bool> m_roundMetaCancel;
    QList<QFutureWatcherBase *> m_roundMetaWatchers;

    // 64 MiB LRU 轮次预取缓存
    SmbRoundPrefetchCache m_roundPrefetchCache;
    std::shared_ptr<std::atomic_bool> m_prefetchCancel;
    QFutureWatcher<void> m_prefetchWatcher;
    int m_lastBrowseDirection = 1;
    quint32 m_lastOpenedRound = 0;

    QString m_contextRecordDir;
    QString m_listRoot;
    QString m_storageRoot;
    SmbStorageInfo m_lastStorageInfo;
    bool m_autoOpenSingle = false;
    quint32 m_autoOpenRound = 0;
    bool m_deletePending = false;
    quint16 m_deleteSeq = 0;
    quint64 m_deleteId = 0;
    QString m_deleteDirectory;
    QVector<DeleteTarget> m_deleteQueue;
    int m_deleteTotal = 0;
    int m_deleteSucceeded = 0;
    QStringList m_deleteFailures;
    bool m_downloadPending = false;
    QString m_lastDownloadDir;
    std::shared_ptr<std::atomic_bool> m_downloadCancel;
    QFutureWatcher<SmbDownloadResult> m_downloadReader;
    QVector<SmbRecordInfo> m_records;
    bool m_replayMode = false;
    struct RecordListResult { QVector<SmbRecordInfo> records; QString error; };
    QFutureWatcher<RecordListResult> m_listReader;
    QFutureWatcher<SmbStorageInfo> m_storageReader;
    QFutureWatcher<SmbReplayRecording> m_recordReader;
    std::shared_ptr<std::atomic_bool> m_recordOpenCancel;

    struct PlotRequest {
        std::shared_ptr<const SmbReplayRecording> record;
        quint64 first = 0, end = 0;
        quint32 mask = 0;
        int targetBuckets = SmbReplayDefaultTargetBuckets;
        bool operator==(const PlotRequest &other) const {
            return record == other.record && first == other.first && end == other.end &&
                   mask == other.mask && targetBuckets == other.targetBuckets;
        }
        bool operator!=(const PlotRequest &other) const {
            return !(*this == other);
        }
    };
    struct Screen {
        QPointer<WaveformWidget> plot;
        std::shared_ptr<const SmbReplayRecording> record;
        quint32 mask = 0;
        quint64 openId = 0;
        SmbRecordInfo pendingRecord;
        quint32 pendingRound = 0;
        bool resetView = false;
        bool lastCacheHit = false;
        QString error;
        PlotRequest wanted, loaded;
        SmbReplayWindow window;
        PlotRequest zoomWanted, zoomLoaded;
        SmbReplayWindow zoomWindow;
    };
    QHash<int, Screen> m_screens;
    QFutureWatcher<SmbReplayWindow> m_windowReader;
    int m_windowScreen = -1;
    bool m_loadingIsZoom = false;
    PlotRequest m_loadingWindow;
    int m_fftSamplePoints = 0;
    std::shared_ptr<std::atomic_bool> m_windowCancel;
    QFutureWatcher<QString> m_exportReader;
    std::shared_ptr<std::atomic_bool> m_exportCancel;
    QPointer<QProgressDialog> m_exportProgressDialog;
    QString m_exportPath;
    quint64 m_treeRevision = 0;
    quint64 m_nextOpenId = 0;
    quint64 m_loadingOpenId = 0;
    int m_loadingScreen = -1;
    QTimer m_windowTimer;
    QTimer m_measureTimer;
    int m_measureRange = 1; // 默认当前视窗 (WaveformWidget::MeasureRange::View)
    CursorRef m_measureCursorStart;
    CursorRef m_measureCursorEnd;
    PlotRequest m_measureRequest, m_loadingMeasurement, m_loadedMeasurement;
    QFutureWatcher<QVector<SmbChannelMeasurement>> m_measureReader;
    QVector<SmbChannelMeasurement> m_measurements;
    std::shared_ptr<std::atomic_bool> m_measureCancel;
};

#endif // RECORD_REPLAY_DIALOG_H
