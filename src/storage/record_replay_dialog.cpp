#include "record_replay_dialog.h"
#include "http_range_record_client.h"

#include "dataparser.h"
#include "plotarea.h"
#include "replay_timeline_bar.h"
#include "scope_device_backend.h"
#include "scope_dsp.h"
#include "scope_icons.h"
#include "scope_thread_pools.h"
#include "waveformmodel.h"
#include "waveformwidget.h"
#include "voltageconverter.h"

#include <QAction>
#include <QApplication>
#include <QButtonGroup>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QScrollArea>
#include <QSet>
#include <QSettings>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QTableView>
#include <QToolButton>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>

namespace {
constexpr int kRoundEagerMetaThreshold = 64;
constexpr int kRoundKeyDebounceMs = 60;
constexpr int kPrefetchRadius = 8;

bool isNetworkPath(const QString &path)
{
    const QString trimmed = path.trimmed();
    return HttpRangeRecordClient::isHttp(trimmed) || trimmed.startsWith(QLatin1String("//")) || trimmed.startsWith(QLatin1String("\\\\"));
}

QString recordType(const SmbRecordInfo &info)
{
    if (info.triggerRun) return QStringLiteral("触发运行");
    return info.finite ? QStringLiteral("单次触发") : QStringLiteral("连续记录");
}

QString recordState(const SmbRecordInfo &info)
{
    if (!info.finalized) return info.endStatus ? QStringLiteral("收尾异常") : QStringLiteral("未收尾");
    if (info.endStatus == FRAME_STATUS_OK) {
        if (info.fifoOverflows > 0) return QStringLiteral("已结束(有丢点)");
        if (info.hasEffectiveRateShortfall()) return QStringLiteral("已结束(速率偏低)");
        return QStringLiteral("完整");
    }
    return QStringLiteral("已中断");
}

QString chipStyle(bool anomaly = false)
{
    if (anomaly) {
        return QStringLiteral(
            "QPushButton { background:#1A1412; color:#E8B66D; border:1px solid #4A3520;"
            " border-radius:4px; padding:1px 4px; min-height:0px; min-width:0px; font-size:11px; }"
            "QPushButton:hover { border-color:#F59E0B; color:#FDE68A; }"
            "QPushButton:checked { background:#3B2412; border-color:#F59E0B; color:#FEF3C7; font-weight:bold; }");
    }
    return QStringLiteral(
        "QPushButton { background:#0F1722; color:#8FA6BE; border:1px solid #223247;"
        " border-radius:4px; padding:1px 4px; min-height:0px; min-width:0px; font-size:11px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#E2F1FC; }"
        "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; font-weight:bold; }");
}

QString windowMeasurements(const SmbReplayWindow &window, const SmbRecordInfo &info, quint32 mask)
{
    if (!mask || qPopulationCount(mask) != 1 || window.spans.isEmpty()) return {};
    const int ch = qCountTrailingZeroBits(mask);
    const auto best = std::max_element(window.spans.cbegin(), window.spans.cend(),
        [](const SmbReplaySpan &a, const SmbReplaySpan &b) { return a.pointCount < b.pointCount; });
    if (ch >= best->channels.size()) return {};
    const auto &samples = best->channels.at(ch);
    if (samples.isEmpty()) return {};
    const auto range = std::minmax_element(samples.cbegin(), samples.cend());
    const double scale = info.channelScaleVPerLsb(ch);
    const double vpp = (*range.second - *range.first) * scale;
    if (best->bucketPoints > 1u) {
        return QStringLiteral(" · CH%1 峰峰值 %2 V").arg(ch).arg(vpp, 0, 'g', 5);
    }
    const double rms = WaveformModel::rmsVoltage(samples, scale, info.channelOffsetV(ch));
    const int recentPts = int(qMin<quint64>(
        quint64(samples.size()), WaveformWidget::recentMeasurePointCount(info.sampleRate)));
    const auto measurementSamples = samples.mid(samples.size() - recentPts);
    const double frequency = WaveformModel::estimateFrequencyHz(measurementSamples, info.sampleRate);
    return QStringLiteral(" · CH%1 峰峰值 %2 V，有效值 %3 V，频率 %4")
        .arg(ch).arg(vpp, 0, 'g', 5).arg(rms, 0, 'g', 5)
        .arg(frequency > 0 ? QStringLiteral("%1 Hz").arg(frequency, 0, 'g', 6) : QStringLiteral("--"));
}

} // namespace

// ============================================================================
// RecordReplayPanel 构造与销毁
// ============================================================================

RecordReplayPanel::RecordReplayPanel(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("recordReplayPanel"));
    setMinimumWidth(308);

    m_recentDirs = QSettings().value(QStringLiteral("replay/recentDirs")).toStringList();

    // 构建外部挂接的波形区顶部抬头条（包含 相对T0 / 绝对时标 切换）
    buildScreenHeaderBar();

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(6);

    // 隐藏 m_root 作为当前根目录的规范存储（对外逻辑与旧版完全一致）
    m_root = new QLineEdit(this);
    m_root->hide();

    // ---- 1. 统一来源条 + 磁盘空间细进度条 ----
    auto *srcCard = new QFrame(this);
    srcCard->setObjectName(QStringLiteral("replaySourceCard"));
    srcCard->setStyleSheet(QStringLiteral(
        "QFrame#replaySourceCard { background:#0C131F; border:1px solid #1E2E42; border-radius:6px; }"));
    auto *srcLay = new QVBoxLayout(srcCard);
    srcLay->setContentsMargins(6, 6, 6, 6);
    srcLay->setSpacing(5);

    auto *srcRow = new QHBoxLayout;
    srcRow->setContentsMargins(0, 0, 0, 0);
    srcRow->setSpacing(4);

    m_sharePicker = new QToolButton(srcCard);
    m_sharePicker->setObjectName(QStringLiteral("recordSharePicker"));
    m_sharePicker->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Server, QColor(0x38, 0xBD, 0xF8), 14));
    m_sharePicker->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_sharePicker->setText(QStringLiteral("设备共享"));
    m_sharePicker->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_sharePicker->setFixedHeight(26);
    m_sharePicker->setPopupMode(QToolButton::InstantPopup);
    m_sharePicker->setStyleSheet(QStringLiteral(
        "QToolButton#recordSharePicker { background:#111B29; color:#E2ECF7; border:1px solid #26384E;"
        " border-radius:4px; padding:0 18px 0 7px; font-size:11px; font-weight:600; text-align:left; }"
        "QToolButton#recordSharePicker:hover:enabled { border-color:#38BDF8; color:#FFFFFF; }"));
    m_shareMenu = new QMenu(m_sharePicker);
    m_sharePicker->setMenu(m_shareMenu);
    rebuildShareMenu();

    m_browse = new QPushButton(srcCard);
    m_browse->setObjectName(QStringLiteral("browseRecordDir"));
    m_browse->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Folder, QColor(0x94, 0xA3, 0xB8), 14));
    m_browse->setFixedSize(26, 26);
    m_browse->setToolTip(QStringLiteral("打开本地记录目录…"));
    m_browse->setCursor(Qt::PointingHandCursor);

    m_refresh = new QPushButton(srcCard);
    m_refresh->setObjectName(QStringLiteral("refreshRecordDir"));
    m_refresh->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Refresh, QColor(0x94, 0xA3, 0xB8), 14));
    m_refresh->setFixedSize(26, 26);
    m_refresh->setToolTip(QStringLiteral("重新扫描记录目录"));
    m_refresh->setCursor(Qt::PointingHandCursor);

    m_sourceMode = new QComboBox(srcCard);
    m_sourceMode->setObjectName(QStringLiteral("recordSourceMode"));
    m_sourceMode->addItems({QStringLiteral("Samba 共享 (SMB 445)"),
                            QStringLiteral("HTTP Range (:9088 免共享直连)"),
                            QStringLiteral("本地记录目录")});
    srcLay->addWidget(m_sourceMode);
    connect(m_sourceMode, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
        if (index == 2) {
            m_browse->click();
            updateSourceButtonLabel();
        } else {
            emit remoteSourceRequested(index == 1);
        }
    });
    m_httpAddress = new QLineEdit(srcCard);
    m_httpAddress->setObjectName(QStringLiteral("recordHttpAddress"));
    m_httpAddress->setPlaceholderText(QStringLiteral("http://设备地址:9088"));
    m_httpAddress->hide();
    srcRow->addWidget(m_httpAddress, 1);
    srcRow->addWidget(m_sharePicker, 1);
    srcRow->addWidget(m_browse, 0);
    srcRow->addWidget(m_refresh, 0);
    srcLay->addLayout(srcRow);

    m_storageBar = new QProgressBar(srcCard);
    m_storageBar->setObjectName(QStringLiteral("replayStorageProgress"));
    m_storageBar->setRange(0, 1000);
    m_storageBar->setValue(0);
    m_storageBar->setTextVisible(false);
    m_storageBar->setFixedHeight(4);
    m_storageBar->setStyleSheet(QStringLiteral(
        "QProgressBar { background:#131E2D; border:none; border-radius:2px; }"
        "QProgressBar::chunk { background:#34D399; border-radius:2px; }"));
    srcLay->addWidget(m_storageBar);

    m_storageLabel = new QLabel(QStringLiteral("存储空间：等待读取…"), srcCard);
    m_storageLabel->setObjectName(QStringLiteral("deviceStorageSummary"));
    m_storageLabel->setStyleSheet(QStringLiteral(
        "color:#889FB8; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:11px; background:transparent;"));
    srcLay->addWidget(m_storageLabel);
    layout->addWidget(srcCard);

    // ---- 2. 搜索 + 排序 + 5 枚带计数筛选胶囊 ----
    auto *searchRow = new QHBoxLayout;
    searchRow->setContentsMargins(0, 0, 0, 0);
    searchRow->setSpacing(4);

    m_searchEdit = new QLineEdit(this);
    m_searchEdit->setObjectName(QStringLiteral("recordSearchEdit"));
    m_searchEdit->setPlaceholderText(QStringLiteral("搜索 #号 / 通道 / 日期…"));
    m_searchEdit->setClearButtonEnabled(true);
    m_searchEdit->setFixedHeight(26);
    connect(m_searchEdit, &QLineEdit::textChanged, this, [this](const QString &txt) {
        if (m_recordModel) {
            m_recordModel->setSearchText(txt);
            updateFilterChipTexts();
        }
    });

    m_sortCombo = new QComboBox(this);
    m_sortCombo->setObjectName(QStringLiteral("recordSortCombo"));
    m_sortCombo->setFixedHeight(26);
    m_sortCombo->setFixedWidth(66);
    m_sortCombo->addItems({QStringLiteral("最新"), QStringLiteral("最早"), QStringLiteral("轮次多")});
    m_sortCombo->setToolTip(QStringLiteral("记录列表排序方式"));
    connect(m_sortCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_recordModel)
            m_recordModel->setSortOrder(static_cast<RecordListModel::SortOrder>(qBound(0, idx, 2)));
    });

    searchRow->addWidget(m_searchEdit, 1);
    searchRow->addWidget(m_sortCombo, 0);
    layout->addLayout(searchRow);

    auto *chipRow = new QHBoxLayout;
    chipRow->setContentsMargins(0, 0, 0, 0);
    chipRow->setSpacing(3);
    auto *typeGrp = new QButtonGroup(this);
    static const char *kChipLabels[RecordListModel::FilterCount] = {"全部", "触发", "单次", "连续", "⚠异常"};
    for (int i = 0; i < RecordListModel::FilterCount; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kChipLabels[i]), this);
        btn->setObjectName(QStringLiteral("recordFilterBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setFixedHeight(23);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setStyleSheet(chipStyle(i == RecordListModel::FilterAnomaly));
        typeGrp->addButton(btn, i);
        chipRow->addWidget(btn, i == 0 ? 1 : 0);
        m_typeFilterBtns[i] = btn;
        connect(btn, &QPushButton::clicked, this, [this, i]() {
            if (m_recordModel) {
                m_recordModel->setFilterType(static_cast<RecordListModel::FilterType>(i));
                updateFilterChipTexts();
            }
        });
    }
    m_typeFilterBtns[0]->setChecked(true);
    layout->addLayout(chipRow);

    // ---- 3. 上下可拖 QSplitter（上：卡片记录库；下：虚拟轮次表 / 记录详情卡） ----
    m_splitter = new QSplitter(Qt::Vertical, this);
    m_splitter->setObjectName(QStringLiteral("replayLeftSplitter"));
    m_splitter->setChildrenCollapsible(false);
    m_splitter->setHandleWidth(5);

    // 3A. 上半区：日期分组 2 行卡片列表
    m_recordModel = new RecordListModel(this);
    m_recordView = new QListView(m_splitter);
    m_recordView->setObjectName(QStringLiteral("storedRecordsListView"));
    m_recordView->setModel(m_recordModel);
    m_recordView->setItemDelegate(new RecordCardDelegate(m_recordModel, m_recordView));
    m_recordView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_recordView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_recordView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_recordView->setMouseTracking(true);
    m_recordView->setUniformItemSizes(false);
    m_recordView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_recordView->setMinimumHeight(110);
    m_recordView->setStyleSheet(QStringLiteral(
        "QListView#storedRecordsListView { background:#080E17; border:1px solid #1C2B3E; border-radius:6px; outline:0; padding:2px; }"));
    m_splitter->addWidget(m_recordView);

    connect(m_recordView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &RecordReplayPanel::onRecordSelectionChanged);
    connect(m_recordView->selectionModel(), &QItemSelectionModel::currentChanged,
            this, [this](const QModelIndex &, const QModelIndex &) { onRecordSelectionChanged(); });
    connect(m_recordView, &QListView::doubleClicked, this, [this](const QModelIndex &idx) {
        if (m_recordModel->recordAt(idx)) openSelectedRecord();
    });
    connect(m_recordView, &QListView::customContextMenuRequested,
            this, &RecordReplayPanel::showRecordContextMenu);

    // 3B. 下半区：上下文 QStackedWidget（虚拟轮次表 / 记录详情卡 / 空态）
    m_contextStack = new QStackedWidget(m_splitter);
    m_contextStack->setMinimumHeight(140);

    // Page 0: 虚拟轮次浏览器（万级轮次 O(1) 滚动，零“展开更多”分页）
    m_roundBrowserPane = new QWidget(m_contextStack);
    auto *rbLay = new QVBoxLayout(m_roundBrowserPane);
    rbLay->setContentsMargins(0, 2, 0, 0);
    rbLay->setSpacing(4);

    auto *rbHeaderRow = new QHBoxLayout;
    rbHeaderRow->setContentsMargins(2, 0, 2, 0);
    rbHeaderRow->setSpacing(6);
    m_roundPaneTitle = new QLabel(QStringLiteral("触发轮次"), m_roundBrowserPane);
    m_roundPaneTitle->setStyleSheet(QStringLiteral("color:#7DD3FC; font-weight:bold; font-size:11px;"));
    rbHeaderRow->addWidget(m_roundPaneTitle, 1);

    m_roundJumpEdit = new QLineEdit(m_roundBrowserPane);
    m_roundJumpEdit->setObjectName(QStringLiteral("roundQuickJumpEdit"));
    m_roundJumpEdit->setPlaceholderText(QStringLiteral("#轮号 / HH:mm"));
    m_roundJumpEdit->setFixedHeight(22);
    m_roundJumpEdit->setFixedWidth(104);
    m_roundJumpEdit->setToolTip(QStringLiteral("输入轮号（如 3500）或时刻（如 14:25:10）按回车快速定位"));
    connect(m_roundJumpEdit, &QLineEdit::returnPressed, this, [this]() {
        const int row = m_roundModel ? m_roundModel->findRowByQuery(m_roundJumpEdit->text()) : -1;
        if (row >= 0 && m_roundTable) {
            const QModelIndex idx = m_roundModel->index(row, 0);
            m_roundTable->setCurrentIndex(idx);
            m_roundTable->scrollTo(idx, QAbstractItemView::PositionAtCenter);
            const quint32 r = m_roundModel->roundAtRow(row);
            if (r > 0) openRoundForActiveScreen(r);
        }
    });
    rbHeaderRow->addWidget(m_roundJumpEdit, 0);
    rbLay->addLayout(rbHeaderRow);

    m_indexProgressBar = new QProgressBar(m_roundBrowserPane);
    m_indexProgressBar->setObjectName(QStringLiteral("roundFallbackIndexProgress"));
    m_indexProgressBar->setRange(0, 100);
    m_indexProgressBar->setFixedHeight(14);
    m_indexProgressBar->setStyleSheet(QStringLiteral(
        "QProgressBar { background:#0B131F; border:1px solid #24384E; border-radius:3px; color:#E0F4FF; font-size:10px; text-align:center; }"
        "QProgressBar::chunk { background:#1D6F96; border-radius:2px; }"));
    m_indexProgressBar->hide();
    rbLay->addWidget(m_indexProgressBar);

    auto *evRow = new QHBoxLayout;
    evRow->setContentsMargins(0, 0, 0, 0);
    evRow->setSpacing(3);
    auto *evGrp = new QButtonGroup(m_roundBrowserPane);
    static const char *kEvLabels[RoundTableModel::EventFilterCount] = {"全部", "边沿", "自动", "强制"};
    for (int i = 0; i < RoundTableModel::EventFilterCount; ++i) {
        auto *b = new QPushButton(QString::fromUtf8(kEvLabels[i]), m_roundBrowserPane);
        b->setObjectName(QStringLiteral("roundEventChip%1").arg(i));
        b->setCheckable(true);
        b->setFixedHeight(21);
        b->setCursor(Qt::PointingHandCursor);
        b->setStyleSheet(chipStyle(false));
        evGrp->addButton(b, i);
        evRow->addWidget(b, 1);
        m_roundEventBtns[i] = b;
        connect(b, &QPushButton::clicked, this, [this, i]() {
            if (m_roundModel) {
                m_roundModel->setEventFilter(static_cast<RoundTableModel::EventFilter>(i));
                updateRoundFilterChipTexts();
            }
            if (m_roundEventFilter) {
                const QSignalBlocker blk(m_roundEventFilter);
                m_roundEventFilter->setCurrentIndex(i);
            }
            if (m_timelineBar)
                m_timelineBar->setOnlyEdgeFilter(i == RoundTableModel::EventEdge);
        });
    }
    m_roundEventBtns[0]->setChecked(true);
    rbLay->addLayout(evRow);

    // 隐藏同步 QComboBox（保持 roundEventFilterCombo() 接口向后兼容）
    m_roundEventFilter = new QComboBox(this);
    m_roundEventFilter->addItems({QStringLiteral("全部轮次"), QStringLiteral("仅边沿"),
                                  QStringLiteral("仅自动"), QStringLiteral("强制/软触")});
    m_roundEventFilter->hide();
    connect(m_roundEventFilter, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        const int clamped = qBound(0, idx, int(RoundTableModel::EventFilterCount) - 1);
        if (m_roundEventBtns[clamped]) m_roundEventBtns[clamped]->setChecked(true);
        if (m_roundModel) {
            m_roundModel->setEventFilter(static_cast<RoundTableModel::EventFilter>(clamped));
            updateRoundFilterChipTexts();
        }
        if (m_timelineBar)
            m_timelineBar->setOnlyEdgeFilter(clamped == RoundTableModel::EventEdge);
    });

    m_roundModel = new RoundTableModel(this);
    m_roundTable = new QTableView(m_roundBrowserPane);
    m_roundTable->setObjectName(QStringLiteral("virtualRoundTableView"));
    m_roundTable->setModel(m_roundModel);
    m_roundTable->setItemDelegateForColumn(RoundTableModel::ColEvent, new RoundEventBadgeDelegate(m_roundTable));
    m_roundTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_roundTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_roundTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_roundTable->setAlternatingRowColors(true);
    m_roundTable->setShowGrid(false);
    m_roundTable->setWordWrap(false);
    m_roundTable->verticalHeader()->setVisible(false);
    m_roundTable->verticalHeader()->setDefaultSectionSize(24);
    m_roundTable->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_roundTable->horizontalHeader()->setHighlightSections(false);
    m_roundTable->horizontalHeader()->setSectionResizeMode(RoundTableModel::ColRound, QHeaderView::Fixed);
    m_roundTable->horizontalHeader()->setSectionResizeMode(RoundTableModel::ColTime, QHeaderView::Stretch);
    m_roundTable->horizontalHeader()->setSectionResizeMode(RoundTableModel::ColDelta, QHeaderView::Interactive);
    m_roundTable->horizontalHeader()->setSectionResizeMode(RoundTableModel::ColEvent, QHeaderView::Fixed);
    m_roundTable->setColumnWidth(RoundTableModel::ColRound, 46);
    m_roundTable->setColumnWidth(RoundTableModel::ColDelta, 64);
    m_roundTable->setColumnWidth(RoundTableModel::ColEvent, 48);
    m_roundTable->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_roundTable->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_roundTable->setMouseTracking(true);
    m_roundTable->installEventFilter(this);
    m_roundTable->setStyleSheet(QStringLiteral(
        "QTableView#virtualRoundTableView { background:#09101A; alternate-background-color:#0D1522;"
        " border:1px solid #1C2B3E; border-radius:6px; outline:0; }"
        "QTableView#virtualRoundTableView::item:selected { background:#163D5C; color:#FFFFFF; }"
        "QTableView#virtualRoundTableView::item:hover:!selected { background:#142234; }"));
    rbLay->addWidget(m_roundTable, 1);

    connect(m_roundTable, &QTableView::clicked, this, [this](const QModelIndex &idx) {
        if (!idx.isValid() || !m_roundModel) return;
        const quint32 r = m_roundModel->roundAtRow(idx.row());
        if (r == 0) return;
        const SmbRecordInfo *rec = currentSelectedRecord();
        if (rec && rec->triggerRun) {
            m_roundDebounceTimer.stop();
            openRecordDirect(*rec, r);
        }
    });

    m_roundDebounceTimer.setSingleShot(true);
    m_roundDebounceTimer.setInterval(kRoundKeyDebounceMs);
    connect(&m_roundDebounceTimer, &QTimer::timeout, this, [this]() {
        if (m_debouncedRound == 0 || m_debouncedDir.isEmpty()) return;
        for (const auto &rec : m_records) {
            if (rec.directory == m_debouncedDir && rec.triggerRun) {
                openRecordDirect(rec, m_debouncedRound);
                break;
            }
        }
    });

    m_contextStack->addWidget(m_roundBrowserPane); // index 0

    // Page 1: 单次/连续记录详情卡
    m_detailCardPane = new QWidget(m_contextStack);
    auto *detOuter = new QVBoxLayout(m_detailCardPane);
    detOuter->setContentsMargins(0, 2, 0, 0);
    detOuter->setSpacing(6);

    auto *detCard = new QFrame(m_detailCardPane);
    detCard->setObjectName(QStringLiteral("recordDetailCardFrame"));
    detCard->setStyleSheet(QStringLiteral(
        "QFrame#recordDetailCardFrame { background:#0C1420; border:1px solid #1E2E42; border-radius:6px; }"));
    auto *detLay = new QVBoxLayout(detCard);
    detLay->setContentsMargins(10, 8, 10, 8);
    detLay->setSpacing(6);

    auto *detHdr = new QHBoxLayout;
    detHdr->setContentsMargins(0, 0, 0, 0);
    m_detailTitleLbl = new QLabel(QStringLiteral("记录详情"), detCard);
    m_detailTitleLbl->setStyleSheet(QStringLiteral("color:#E2ECF7; font-weight:bold; font-size:12px; background:transparent;"));
    m_detailIntegrityLbl = new QLabel(detCard);
    m_detailIntegrityLbl->setStyleSheet(QStringLiteral("font-size:11px; font-weight:bold; background:transparent;"));
    detHdr->addWidget(m_detailTitleLbl, 1);
    detHdr->addWidget(m_detailIntegrityLbl, 0);
    detLay->addLayout(detHdr);

    auto *detScroll = new QScrollArea(detCard);
    detScroll->setWidgetResizable(true);
    detScroll->setFrameShape(QFrame::NoFrame);
    detScroll->setStyleSheet(QStringLiteral("background:transparent;"));
    m_detailBodyLbl = new QLabel(detScroll);
    m_detailBodyLbl->setWordWrap(true);
    m_detailBodyLbl->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    m_detailBodyLbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_detailBodyLbl->setStyleSheet(QStringLiteral(
        "color:#A8BDD4; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:11px; line-height:1.45; background:transparent;"));
    detScroll->setWidget(m_detailBodyLbl);
    detLay->addWidget(detScroll, 1);

    auto *detBtnRow = new QHBoxLayout;
    detBtnRow->setContentsMargins(0, 0, 0, 0);
    detBtnRow->setSpacing(6);

    m_continuityBtn = new QPushButton(QStringLiteral("波形连续性检测…"), detCard);
    m_continuityBtn->setObjectName(QStringLiteral("continuityCheckBtn"));
    m_continuityBtn->setFixedHeight(26);
    m_continuityBtn->setEnabled(false);
    m_continuityBtn->setCursor(Qt::PointingHandCursor);
    m_continuityBtn->setToolTip(QStringLiteral("流式扫描当前打开记录是否存在跳变断点、斜率折点、平直卡死或采样率不足"));
    connect(m_continuityBtn, &QPushButton::clicked, this, &RecordReplayPanel::continuityCheckRequested);

    m_detailChannelNamesBtn = new QPushButton(QStringLiteral("通道名称…"), detCard);
    m_detailChannelNamesBtn->setObjectName(QStringLiteral("detailChannelNamesBtn"));
    m_detailChannelNamesBtn->setFixedHeight(26);
    m_detailChannelNamesBtn->setEnabled(false);
    m_detailChannelNamesBtn->setCursor(Qt::PointingHandCursor);
    m_detailChannelNamesBtn->setToolTip(QStringLiteral("编辑当前记录的通道名称，或一键套用实时示波通道名称"));
    connect(m_detailChannelNamesBtn, &QPushButton::clicked, this, [this]() {
        if (const auto *rec = currentSelectedRecord()) {
            editChannelNamesForRecord(*rec);
        } else {
            editActiveRecordChannelNames();
        }
    });

    detBtnRow->addWidget(m_continuityBtn, 3);
    detBtnRow->addWidget(m_detailChannelNamesBtn, 2);
    detLay->addLayout(detBtnRow);

    detOuter->addWidget(detCard, 1);
    m_contextStack->addWidget(m_detailCardPane); // index 1

    // Page 2: 空态提示
    m_contextEmptyLbl = new QLabel(QStringLiteral("在上方列表选择一条记录\n查看触发轮次或记录详情"), m_contextStack);
    m_contextEmptyLbl->setAlignment(Qt::AlignCenter);
    m_contextEmptyLbl->setStyleSheet(QStringLiteral(
        "color:#64748B; font-size:12px; background:#0A1019; border:1px dashed #1F2E42; border-radius:6px; padding:14px;"));
    m_contextStack->addWidget(m_contextEmptyLbl); // index 2
    m_contextStack->setCurrentIndex(2);

    m_splitter->addWidget(m_contextStack);
    m_splitter->setStretchFactor(0, 42);
    m_splitter->setStretchFactor(1, 58);

    const QVariant savedSplit = QSettings().value(QStringLiteral("replay/leftSplitterSizes"));
    if (savedSplit.isValid()) {
        const QByteArray state = savedSplit.toByteArray();
        if (!state.isEmpty()) m_splitter->restoreState(state);
    } else {
        m_splitter->setSizes({240, 320});
    }
    connect(m_splitter, &QSplitter::splitterMoved, this, [this](int, int) {
        QSettings().setValue(QStringLiteral("replay/leftSplitterSizes"), m_splitter->saveState());
    });
    layout->addWidget(m_splitter, 1);

    // ---- 4. 固定底部操作栏 + 细下载进度条 ----
    m_downloadProgress = new QProgressBar(this);
    m_downloadProgress->setObjectName(QStringLiteral("downloadRecordProgress"));
    m_downloadProgress->setRange(0, 100);
    m_downloadProgress->setValue(0);
    m_downloadProgress->setFixedHeight(16);
    m_downloadProgress->hide();
    layout->addWidget(m_downloadProgress);

    auto *actionRow = new QHBoxLayout;
    actionRow->setContentsMargins(0, 0, 0, 0);
    actionRow->setSpacing(5);

    m_open = new QPushButton(QStringLiteral("打开"), this);
    m_open->setObjectName(QStringLiteral("openStoredRecord"));
    m_open->setProperty("btnRole", QStringLiteral("primary"));
    m_open->setFixedHeight(28);
    m_open->setMinimumWidth(0);
    m_open->setCursor(Qt::PointingHandCursor);

    m_download = new QPushButton(QStringLiteral("下载"), this);
    m_download->setObjectName(QStringLiteral("downloadStoredRecord"));
    m_download->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Download, QColor(0x94, 0xA3, 0xB8), 13));
    m_download->setFixedHeight(28);
    m_download->setMinimumWidth(0);
    m_download->setCursor(Qt::PointingHandCursor);

    m_delete = new QPushButton(QStringLiteral("删除"), this);
    m_delete->setObjectName(QStringLiteral("deleteStoredRecord"));
    m_delete->setProperty("btnRole", QStringLiteral("danger"));
    m_delete->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::Trash, QColor(0xE0, 0x7A, 0x84), 13));
    m_delete->setFixedHeight(28);
    m_delete->setMinimumWidth(0);
    m_delete->setCursor(Qt::PointingHandCursor);

    m_moreBtn = new QToolButton(this);
    m_moreBtn->setObjectName(QStringLiteral("replayMoreActionsBtn"));
    m_moreBtn->setIcon(ScopeIcons::glyph(ScopeIcons::Glyph::More, QColor(0x94, 0xA3, 0xB8), 14));
    m_moreBtn->setFixedSize(28, 28);
    m_moreBtn->setPopupMode(QToolButton::InstantPopup);
    m_moreBtn->setToolTip(QStringLiteral("导出与更多操作"));
    m_moreBtn->setCursor(Qt::PointingHandCursor);
    m_moreBtn->setStyleSheet(QStringLiteral(
        "QToolButton#replayMoreActionsBtn::menu-indicator { image: none; width: 0px; }"));
    m_moreMenu = new QMenu(m_moreBtn);
    m_actExportTdms = m_moreMenu->addAction(QStringLiteral("导出波形为 NI TDMS (.tdms)…"), this, &RecordReplayPanel::exportSelectionTdms);
    m_actExportCsv = m_moreMenu->addAction(QStringLiteral("导出选中区间为 CSV (.csv)…"), this, &RecordReplayPanel::exportSelectionCsv);
    m_moreMenu->addSeparator();
    m_actEditChannelNames = m_moreMenu->addAction(QStringLiteral("编辑通道名称…"), this, &RecordReplayPanel::editActiveRecordChannelNames);
    m_actApplyLiveChannelNames = m_moreMenu->addAction(QStringLiteral("套用当前示波通道名称"), this, &RecordReplayPanel::applyLiveChannelNamesToActiveRecord);
    m_moreMenu->addSeparator();
    m_actContinuity = m_moreMenu->addAction(QStringLiteral("波形连续性检测…"), this, &RecordReplayPanel::continuityCheckRequested);
    m_actOpenDownloaded = m_moreMenu->addAction(QStringLiteral("打开刚才下载的目录"), this, [this]() {
        if (!m_lastDownloadDir.isEmpty()) openRoot(m_lastDownloadDir, false, 0);
    });
    m_actOpenDownloaded->setVisible(false);
    m_moreMenu->addSeparator();
    m_moreMenu->addAction(QStringLiteral("清空本地轮次索引缓存"), this, [this]() {
        clearSmbLocalRoundIndexCache();
        emit exportStatus(QStringLiteral("已清空本地轮次索引缓存"));
    });
    m_moreBtn->setMenu(m_moreMenu);

    actionRow->addWidget(m_open, 2);
    actionRow->addWidget(m_download, 2);
    actionRow->addWidget(m_delete, 1);
    actionRow->addWidget(m_moreBtn, 0);
    layout->addLayout(actionRow);

    // 保留隐藏状态标签供测试和日志查询
    m_recordStatus = new QLabel(this);
    m_recordStatus->setObjectName(QStringLiteral("recordStatus"));
    m_recordStatus->hide();
    m_windowStatus = new QLabel(this);
    m_windowStatus->setObjectName(QStringLiteral("recordWindowStatus"));
    m_windowStatus->hide();

    // 信号接线
    connect(m_browse, &QPushButton::clicked, this, [this]() {
        const QString directory = QFileDialog::getExistingDirectory(this, QStringLiteral("选择记录目录"), m_root->text());
        if (directory.isEmpty()) return;
        m_autoOpenSingle = false;
        m_autoOpenRound = 0;
        addRecentDirectory(directory);
        m_root->setText(QDir::toNativeSeparators(directory));
        updateSourceButtonLabel();
        refreshRecords();
    });
    const auto refreshSource = [this]() {
        if (m_sourceMode->currentIndex() != 1) {
            refreshRecords();
            return;
        }
        QString url = m_httpAddress->text().trimmed();
        if (!url.contains("://")) url.prepend("http://");
        if (HttpRangeRecordClient::parseHttpRootUrl(url).isEmpty()) {
            emit exportStatus(QStringLiteral("HTTP 地址无效，请输入 http://设备地址:9088"));
            return;
        }
        openRoot(url, true);
    };
    connect(m_refresh, &QPushButton::clicked, this, refreshSource);
    connect(m_httpAddress, &QLineEdit::returnPressed, this, refreshSource);
    connect(m_open, &QPushButton::clicked, this, &RecordReplayPanel::openSelectedRecord);
    connect(m_download, &QPushButton::clicked, this, [this]() {
        if (m_downloadPending) cancelDownload();
        else downloadSelectedRecords();
    });
    connect(m_delete, &QPushButton::clicked, this, &RecordReplayPanel::deleteSelectedRecords);

    connect(&m_listReader, &QFutureWatcher<RecordListResult>::finished, this, [this]() {
        if (m_listRoot != m_root->text().trimmed()) {
            refreshRecords();
            return;
        }
        const auto result = m_listReader.result();
        m_records = result.records;
        populateRecords();
        if (!result.error.isEmpty()) {
            m_recordStatus->setText(result.error);
            emit exportStatus(result.error);
        }
    });
    connect(&m_storageReader, &QFutureWatcher<SmbStorageInfo>::finished, this, [this]() {
        if (m_storageRoot != m_root->text().trimmed()) {
            refreshStorageInfo();
            return;
        }
        updateStorageLabel(m_storageReader.result());
    });
    connect(&m_recordReader, &QFutureWatcher<SmbReplayRecording>::finished,
            this, &RecordReplayPanel::showRecording);
    connect(&m_exportReader, &QFutureWatcher<QString>::finished, this, [this]() {
        const auto error = m_exportReader.result();
        m_exportCancel.reset();
        if (m_exportProgressDialog) {
            m_exportProgressDialog->hide();
            m_exportProgressDialog->deleteLater();
            m_exportProgressDialog.clear();
        }
        if (error == QStringLiteral("已取消")) {
            emit exportStatus(QStringLiteral("已取消导出波形"));
        } else {
            emit exportStatus(error.isEmpty() ? QStringLiteral("已导出波形 %1").arg(m_exportPath)
                                             : QStringLiteral("导出失败：%1").arg(error));
        }
        updateRecordActions();
    });
    connect(&m_downloadReader, &QFutureWatcher<SmbDownloadResult>::finished, this, [this]() {
        const SmbDownloadResult res = m_downloadReader.result();
        m_downloadPending = false;
        m_downloadCancel.reset();
        m_downloadProgress->hide();
        QString msg;
        if (res.cancelled) {
            msg = QStringLiteral("已取消下载（已完成 %1 条记录）").arg(res.succeededCount);
        } else if (res.failedCount == 0 && res.succeededCount > 0) {
            msg = QStringLiteral("已下载 %1 条记录到 %2")
                .arg(res.succeededCount).arg(QDir::toNativeSeparators(res.destinationRoot));
        } else {
            msg = QStringLiteral("下载完成：成功 %1 条，失败 %2 条%3")
                .arg(res.succeededCount).arg(res.failedCount)
                .arg(res.errors.isEmpty() ? QString() : QStringLiteral("（%1）").arg(res.errors.first()));
        }
        m_recordStatus->setText(msg);
        if (res.succeededCount > 0 && m_actOpenDownloaded) m_actOpenDownloaded->setVisible(true);
        emit exportStatus(msg);
        emit downloadFinished(res);
        updateRecordActions();
    });

    m_windowTimer.setSingleShot(true);
    m_windowTimer.setInterval(25);
    connect(&m_windowTimer, &QTimer::timeout, this, &RecordReplayPanel::loadWindow);
    m_measureTimer.setSingleShot(true);
    m_measureTimer.setInterval(220);
    connect(&m_measureTimer, &QTimer::timeout, this, &RecordReplayPanel::loadMeasurements);

    connect(&m_windowReader, &QFutureWatcher<SmbReplayWindow>::finished, this, [this]() {
        const auto res = m_windowReader.result();
        auto screen = m_screens.find(m_windowScreen);
        const bool wasZoom = m_loadingIsZoom;
        bool updatedActive = false;
        std::shared_ptr<const SmbReplayRecording> finishedRec;
        quint32 finishedMask = 0;
        if (!res.cancelled && screen != m_screens.end()) {
            if (wasZoom) {
                if (screen->zoomWanted == m_loadingWindow) {
                    if (!res.incompleteOverview)
                        screen->zoomLoaded = m_loadingWindow;
                    screen->zoomWindow = res;
                    if (screen->plot)
                        screen->plot->setRecordZoomWindow(screen->zoomWindow,
                                                          m_loadingWindow.first, m_loadingWindow.end);
                    updatedActive = (m_area && screen.key() == m_area->indexOf(m_waveform));
                }
            } else if (screen->wanted == m_loadingWindow) {
                if (!res.incompleteOverview) {
                    screen->loaded = m_loadingWindow;
                    // 触发运行完整单轮窗口读取完毕：写入 64 MiB LRU 预取缓存并触发 ±8 轮后台预取
                    if (screen->record && screen->record->info.triggerRun && screen->record->round > 0 &&
                        m_loadingWindow.first == 0 && m_loadingWindow.end == screen->record->totalPoints) {
                        m_roundPrefetchCache.insert(screen->record->info.directory, screen->record->round,
                                                    m_loadingWindow.mask, screen->record, res);
                        finishedRec = screen->record;
                        finishedMask = m_loadingWindow.mask;
                    }
                }
                screen->window = res;
                if (screen->plot) screen->plot->setRecordWindow(screen->window);
                updatedActive = (m_area && screen.key() == m_area->indexOf(m_waveform));
            }
        }
        m_loadingWindow = {};
        m_windowScreen = -1;
        m_loadingIsZoom = false;
        m_windowCancel.reset();
        updateWindowStatus();
        if (updatedActive) emit windowDataUpdated();
        if (finishedRec)
            scheduleRoundPrefetch(finishedRec->info, finishedRec->round, finishedMask);
        if (!m_windowTimer.isActive()) loadWindow();
    });

    connect(&m_measureReader, &QFutureWatcher<QVector<SmbChannelMeasurement>>::finished, this, [this]() {
        if (m_measureRequest == m_loadingMeasurement && m_measureCancel &&
            !m_measureCancel->load(std::memory_order_relaxed)) {
            m_loadedMeasurement = m_loadingMeasurement;
            m_measurements = m_measureReader.result();
        }
        m_loadingMeasurement = {};
        m_measureCancel.reset();
        emit measurementChanged();
        if (!m_windowTimer.isActive() && m_windowScreen < 0) loadMeasurements();
    });
}

RecordReplayPanel::~RecordReplayPanel()
{
    m_windowTimer.stop();
    m_measureTimer.stop();
    m_roundDebounceTimer.stop();
    cancelRoundPrefetch();
    if (m_prefetchWatcher.isRunning()) m_prefetchWatcher.waitForFinished();
    if (m_downloadCancel) m_downloadCancel->store(true, std::memory_order_relaxed);
    if (m_windowCancel) m_windowCancel->store(true, std::memory_order_relaxed);
    if (m_measureCancel) m_measureCancel->store(true, std::memory_order_relaxed);
    if (m_recordOpenCancel) m_recordOpenCancel->store(true, std::memory_order_relaxed);
    if (m_exportCancel) m_exportCancel->store(true, std::memory_order_relaxed);
    if (m_exportProgressDialog) {
        m_exportProgressDialog->hide();
        delete m_exportProgressDialog;
        m_exportProgressDialog.clear();
    }
    if (m_roundMetaCancel) m_roundMetaCancel->store(true, std::memory_order_relaxed);
    const auto roundWatchers = m_roundMetaWatchers;
    m_roundMetaWatchers.clear();
    for (auto *rw : roundWatchers) {
        if (!rw) continue;
        rw->disconnect(this);
        if (rw->isRunning()) rw->waitForFinished();
        delete rw;
    }
    for (auto *w : {static_cast<QFutureWatcherBase *>(&m_listReader),
                    static_cast<QFutureWatcherBase *>(&m_storageReader),
                    static_cast<QFutureWatcherBase *>(&m_recordReader),
                    static_cast<QFutureWatcherBase *>(&m_windowReader),
                    static_cast<QFutureWatcherBase *>(&m_measureReader),
                    static_cast<QFutureWatcherBase *>(&m_exportReader),
                    static_cast<QFutureWatcherBase *>(&m_downloadReader)}) {
        if (w->isRunning()) w->waitForFinished();
    }
}

QPushButton *RecordReplayPanel::filterButton(int idx) const
{
    if (idx == 0) return m_typeFilterBtns[RecordListModel::FilterAll];
    if (idx == 1) return m_typeFilterBtns[RecordListModel::FilterTriggerRun];
    if (idx == 2) return m_typeFilterBtns[RecordListModel::FilterContinuous];
    if (idx >= 0 && idx < RecordListModel::FilterCount) return m_typeFilterBtns[idx];
    return nullptr;
}

// ============================================================================
// 波形区顶部抬头条（Screen Header Bar）
// ============================================================================

void RecordReplayPanel::buildScreenHeaderBar()
{
    m_screenHeaderBar = new QFrame;
    m_screenHeaderBar->setObjectName(QStringLiteral("replayScreenHeader"));
    m_screenHeaderBar->setFixedHeight(32);
    m_screenHeaderBar->setStyleSheet(QStringLiteral(
        "QFrame#replayScreenHeader { background:#0B121D; border:1px solid #1C2B3F; border-radius:4px; }"));

    auto *lay = new QHBoxLayout(m_screenHeaderBar);
    lay->setContentsMargins(8, 3, 8, 3);
    lay->setSpacing(7);

    m_hdrScreenPill = new QLabel(QStringLiteral("屏 1"), m_screenHeaderBar);
    m_hdrScreenPill->setStyleSheet(QStringLiteral(
        "color:#E0F4FF; background:#0F2E44; border:1px solid #2889B8; border-radius:4px;"
        " padding:1px 7px; font-size:11px; font-weight:bold;"));
    lay->addWidget(m_hdrScreenPill);

    m_hdrTitleLbl = new QLabel(QStringLiteral("从左侧选择存储记录以开始回放"), m_screenHeaderBar);
    m_hdrTitleLbl->setStyleSheet(QStringLiteral("color:#E2ECF7; font-size:12px; font-weight:bold; background:transparent;"));
    lay->addWidget(m_hdrTitleLbl);

    m_hdrEventPill = new QLabel(m_screenHeaderBar);
    m_hdrEventPill->hide();
    lay->addWidget(m_hdrEventPill);

    m_hdrMetaLbl = new QLabel(m_screenHeaderBar);
    m_hdrMetaLbl->setStyleSheet(QStringLiteral(
        "color:#94ADC4; font-family:\"Consolas\", monospace; font-size:11px; background:transparent;"));
    lay->addWidget(m_hdrMetaLbl, 1);

    m_hdrIntegrityPill = new QLabel(m_screenHeaderBar);
    m_hdrIntegrityPill->hide();
    lay->addWidget(m_hdrIntegrityPill);

    m_hdrTimeSrcLbl = new QLabel(m_screenHeaderBar);
    m_hdrTimeSrcLbl->setStyleSheet(QStringLiteral(
        "color:#7E95AE; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:11px; background:transparent;"));
    m_hdrTimeSrcLbl->hide();
    lay->addWidget(m_hdrTimeSrcLbl);

    m_hdrChannelNamesBtn = new QPushButton(QStringLiteral("通道名称"), m_screenHeaderBar);
    m_hdrChannelNamesBtn->setObjectName(QStringLiteral("replayChannelNamesBtn"));
    m_hdrChannelNamesBtn->setFixedHeight(22);
    m_hdrChannelNamesBtn->setEnabled(false);
    m_hdrChannelNamesBtn->setCursor(Qt::PointingHandCursor);
    m_hdrChannelNamesBtn->setToolTip(QStringLiteral("编辑当前回放记录的通道名称，或一键套用当前示波通道名称"));
    m_hdrChannelNamesBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#0F1722; color:#9BC2DB; border:1px solid #26374D;"
        " border-radius:4px; padding:0 9px; font-size:11px; min-height:20px; }"
        "QPushButton:hover:enabled { border-color:#38BDF8; color:#F1F5F9; background:#142436; }"
        "QPushButton:disabled { color:#4B5B6E; border-color:#1B2635; background:#0B111A; }"));
    connect(m_hdrChannelNamesBtn, &QPushButton::clicked, this, &RecordReplayPanel::editActiveRecordChannelNames);
    lay->addWidget(m_hdrChannelNamesBtn, 0);

    // 相对 T0 / 绝对时标 分段胶囊
    auto *timeWrap = new QWidget(m_screenHeaderBar);
    auto *tLay = new QHBoxLayout(timeWrap);
    tLay->setContentsMargins(0, 0, 0, 0);
    tLay->setSpacing(0);
    auto *tGrp = new QButtonGroup(timeWrap);
    m_relTimeBtn = new QPushButton(QStringLiteral("相对 T0"), timeWrap);
    m_absTimeBtn = new QPushButton(QStringLiteral("绝对时标 (%1)").arg(displayTimeZoneShortLabel()), timeWrap);
    m_relTimeBtn->setObjectName(QStringLiteral("replayRelTimeBtn"));
    m_absTimeBtn->setObjectName(QStringLiteral("replayAbsTimeBtn"));
    for (int i = 0; i < 2; ++i) {
        auto *b = (i == 0) ? m_relTimeBtn : m_absTimeBtn;
        b->setCheckable(true);
        b->setFixedHeight(22);
        b->setCursor(Qt::PointingHandCursor);
        const QString rad = (i == 0)
            ? QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px; border-right:none;")
            : QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px;");
        b->setStyleSheet(QStringLiteral(
            "QPushButton { background:#0F1722; color:#8EA4BA; border:1px solid #26374D;"
            " padding:0 9px; font-size:11px; %1 }"
            "QPushButton:hover:enabled { border-color:#38BDF8; color:#F1F5F9; }"
            "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; font-weight:bold; }"
            "QPushButton:disabled { color:#4B5B6E; border-color:#1B2635; background:#0B111A; }")
            .arg(rad));
        tGrp->addButton(b, i);
        tLay->addWidget(b);
    }
    m_relTimeBtn->setChecked(true);
    m_absTimeBtn->setEnabled(false);
    connect(m_relTimeBtn, &QPushButton::clicked, this, [this]() { setAbsoluteTimeMode(false); });
    connect(m_absTimeBtn, &QPushButton::clicked, this, [this]() { setAbsoluteTimeMode(true); });
    lay->addWidget(timeWrap, 0);
}

void RecordReplayPanel::updateScreenHeaderBar()
{
    if (!m_screenHeaderBar) return;
    const int idx = (m_area && m_waveform) ? m_area->indexOf(m_waveform) : 0;
    m_hdrScreenPill->setText(QStringLiteral("屏 %1").arg(qMax(1, idx + 1)));

    const auto screen = m_screens.constFind(idx);
    const auto *record = m_waveform ? m_waveform->replayRecord() : nullptr;

    if (screen != m_screens.cend() && screen->openId) {
        m_hdrTitleLbl->setText(QStringLiteral("正在载入测试 #%1%2…")
            .arg(screen->pendingRecord.recordId)
            .arg(screen->pendingRound ? QStringLiteral(" · 第 %1 轮").arg(screen->pendingRound) : QString()));
        m_hdrEventPill->hide();
        m_hdrMetaLbl->clear();
        m_hdrIntegrityPill->hide();
        m_hdrTimeSrcLbl->hide();
        return;
    }

    if (!record) {
        m_hdrTitleLbl->setText(screen != m_screens.cend() && !screen->error.isEmpty()
            ? screen->error : QStringLiteral("从左侧选择存储记录以开始回放"));
        m_hdrEventPill->hide();
        m_hdrMetaLbl->clear();
        m_hdrIntegrityPill->hide();
        m_hdrTimeSrcLbl->hide();
        return;
    }

    const auto &info = record->info;
    m_hdrTitleLbl->setText(QStringLiteral("测试 #%1").arg(info.recordId));

    // 事件/类型胶囊
    QString evTxt;
    QString evFg = QStringLiteral("#38BDF8"), evBg = QStringLiteral("#0D293D"), evBd = QStringLiteral("#1D678F");
    if (info.triggerRun && record->round > 0) {
        const QString evTag = ReplayTimelineBar::formatEventTag(record->triggerEvent);
        evTxt = QStringLiteral("第 %1 轮 · %2").arg(QLocale().toString(record->round), evTag);
        if (record->triggerEvent == FRAME_TRIGGER_EVENT_AUTO) {
            evFg = QStringLiteral("#FBBF24"); evBg = QStringLiteral("#2B200E"); evBd = QStringLiteral("#73521B");
        } else if (record->triggerEvent == FRAME_TRIGGER_EVENT_FORCED) {
            evFg = QStringLiteral("#FB923C"); evBg = QStringLiteral("#2E1B0E"); evBd = QStringLiteral("#7C461C");
        }
    } else if (info.finite) {
        evTxt = QStringLiteral("单次触发");
        evFg = QStringLiteral("#C4B5FD"); evBg = QStringLiteral("#20183A"); evBd = QStringLiteral("#5B46A8");
    } else {
        evTxt = QStringLiteral("连续记录");
        evFg = QStringLiteral("#34D399"); evBg = QStringLiteral("#0E2A20"); evBd = QStringLiteral("#1E6B50");
    }
    m_hdrEventPill->setText(evTxt);
    m_hdrEventPill->setStyleSheet(QStringLiteral(
        "color:%1; background:%2; border:1px solid %3; border-radius:4px; padding:1px 7px; font-size:11px; font-weight:bold;")
        .arg(evFg, evBg, evBd));
    m_hdrEventPill->show();

    // 关键摘要（时长 / 采样率 / 通道数 / 触发时刻）
    QStringList meta;
    meta << ScopeDsp::formatSiValue(double(info.sampleRate), QStringLiteral("S/s"), 3);
    meta << QStringLiteral("%1 路").arg(qPopulationCount(info.channelMask));
    if (info.sampleRate > 0) {
        const double durMs = double(record->totalPoints) * 1000.0 / double(info.sampleRate);
        meta << ReplayTimelineBar::formatRelativeMs(durMs, durMs, false);
    }
    if (record->roundMeta.valid && record->roundMeta.triggerEpochNs >= 0) {
        const qint64 utcNs = info.toUtcEpochNs(record->roundMeta.triggerEpochNs);
        meta << formatDisplayEpochNsClock(utcNs, 3, false);
    }
    m_hdrMetaLbl->setText(meta.join(QStringLiteral(" · ")));

    // 完整性状态胶囊
    QString intTxt = QStringLiteral("● 完整");
    QString intFg = QStringLiteral("#34D399"), intBg = QStringLiteral("#0D2A20"), intBd = QStringLiteral("#1E6B50");
    if (info.fifoOverflows > 0) {
        intTxt = QStringLiteral("⚠ 丢点 (%1)").arg(info.fifoOverflows);
        intFg = QStringLiteral("#FCA5A5"); intBg = QStringLiteral("#3A161A"); intBd = QStringLiteral("#991B1B");
    } else if (info.hasEffectiveRateShortfall()) {
        intTxt = QStringLiteral("⚠ 速率偏低");
        intFg = QStringLiteral("#FDE68A"); intBg = QStringLiteral("#2D210E"); intBd = QStringLiteral("#8A5D19");
    } else if (!record->complete) {
        intTxt = QStringLiteral("⚠ 未完整");
        intFg = QStringLiteral("#FDE68A"); intBg = QStringLiteral("#2D210E"); intBd = QStringLiteral("#8A5D19");
    }
    m_hdrIntegrityPill->setText(intTxt);
    m_hdrIntegrityPill->setStyleSheet(QStringLiteral(
        "color:%1; background:%2; border:1px solid %3; border-radius:4px; padding:1px 7px; font-size:11px; font-weight:bold;")
        .arg(intFg, intBg, intBd));
    m_hdrIntegrityPill->show();

    if (!info.timeSource.isEmpty() || record->hasAbsoluteTime()) {
        m_hdrTimeSrcLbl->setText(formatTimeSourceLabel(info.timeSource, info.syncUncertaintyNs));
        m_hdrTimeSrcLbl->show();
    } else {
        m_hdrTimeSrcLbl->hide();
    }
}

// ============================================================================
// 键盘加速导航（↑/↓ 60ms 防抖，PgUp/PgDn ±50 轮，Home/End 首末轮）
// ============================================================================

bool RecordReplayPanel::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_roundTable && event->type() == QEvent::KeyPress && m_roundModel) {
        auto *ke = static_cast<QKeyEvent *>(event);
        const int rows = m_roundModel->rowCount();
        if (rows <= 0) return QWidget::eventFilter(watched, event);
        const int cur = m_roundTable->currentIndex().isValid() ? m_roundTable->currentIndex().row() : 0;
        int next = cur;
        bool handled = false;
        if (ke->key() == Qt::Key_Up) {
            next = qMax(0, cur - 1);
            handled = true;
        } else if (ke->key() == Qt::Key_Down) {
            next = qMin(rows - 1, cur + 1);
            handled = true;
        } else if (ke->key() == Qt::Key_PageUp) {
            next = qMax(0, cur - 50);
            handled = true;
        } else if (ke->key() == Qt::Key_PageDown) {
            next = qMin(rows - 1, cur + 50);
            handled = true;
        } else if (ke->key() == Qt::Key_Home) {
            next = 0;
            handled = true;
        } else if (ke->key() == Qt::Key_End) {
            next = rows - 1;
            handled = true;
        } else if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
            const quint32 r = m_roundModel->roundAtRow(cur);
            if (r > 0) openRoundForActiveScreen(r);
            return true;
        }
        if (handled) {
            const QModelIndex targetIdx = m_roundModel->index(next, 0);
            m_roundTable->setCurrentIndex(targetIdx);
            m_roundTable->scrollTo(targetIdx, QAbstractItemView::EnsureVisible);
            const quint32 r = m_roundModel->roundAtRow(next);
            const SmbRecordInfo *rec = currentSelectedRecord();
            if (r > 0 && rec && rec->triggerRun) {
                m_lastBrowseDirection = (next >= cur) ? +1 : -1;
                m_debouncedRound = r;
                m_debouncedDir = rec->directory;
                // 若命中 64 MiB 预取缓存则 0ms 即时切换，否则 60ms 防抖
                const int screenIdx = (m_area && m_waveform) ? m_area->indexOf(m_waveform) : 0;
                const quint32 mask = m_screens.contains(screenIdx) && m_screens[screenIdx].mask
                    ? m_screens[screenIdx].mask : rec->channelMask;
                if (m_roundPrefetchCache.contains(rec->directory, r, mask)) {
                    m_roundDebounceTimer.stop();
                    openRecordDirect(*rec, r);
                } else {
                    m_roundDebounceTimer.start();
                }
            }
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

// ============================================================================
// 设备绑定 / 共享菜单 / 最近目录
// ============================================================================

void RecordReplayPanel::setLiveChannelNameProvider(std::function<std::array<QString, 32>()> provider)
{
    m_liveChannelNameProvider = std::move(provider);
    updateRecordActions();
}

void RecordReplayPanel::editActiveRecordChannelNames()
{
    if (const auto rec = activeReplayRecord()) {
        editChannelNamesForRecord(rec->info);
        return;
    }
    if (const auto *sel = currentSelectedRecord()) {
        editChannelNamesForRecord(*sel);
    }
}

void RecordReplayPanel::applyLiveChannelNamesToActiveRecord()
{
    if (const auto rec = activeReplayRecord()) {
        applyLiveChannelNamesToRecord(rec->info);
        return;
    }
    if (const auto *sel = currentSelectedRecord()) {
        applyLiveChannelNamesToRecord(*sel);
    }
}

void RecordReplayPanel::applyLiveChannelNamesToRecord(const SmbRecordInfo &info)
{
    if (!m_liveChannelNameProvider) return;
    const auto liveNames = m_liveChannelNameProvider();
    std::array<QString, 32> merged = info.channelNames;
    int appliedCount = 0;
    for (int ch = 0; ch < 32; ++ch) {
        if (!(info.channelMask & (1u << ch))) continue;
        const QString alias = liveNames[size_t(ch)].trimmed();
        const QString def = QStringLiteral("CH%1").arg(ch);
        if (!alias.isEmpty() && alias.compare(def, Qt::CaseInsensitive) != 0) {
            merged[size_t(ch)] = alias;
            ++appliedCount;
        }
    }
    if (appliedCount == 0) {
        emit exportStatus(QStringLiteral("当前实时示波中没有与该记录匹配通道的自定义名称"));
        return;
    }
    applyChannelNamesToRecord(info, merged);
}

void RecordReplayPanel::editChannelNamesForRecord(const SmbRecordInfo &info)
{
    SmbRecordInfo latest = info;
    if (!HttpRangeRecordClient::isHttp(info.directory)) loadSmbRecordChannelNames(latest);

    QDialog dlg(this);
    dlg.setObjectName(QStringLiteral("editRecordChannelNamesDialog"));
    dlg.setWindowTitle(QStringLiteral("编辑记录 #%1 通道名称").arg(latest.recordId));
    dlg.setMinimumWidth(420);
    dlg.resize(460, 440);

    auto *root = new QVBoxLayout(&dlg);
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(8);

    auto *hint = new QLabel(
        QStringLiteral("保存后将写入记录目录 channel_names.json（只读目录则保存在本机缓存），"
                       "波形、测量表、FFT 及 CSV/TDMS 导出同步生效。"), &dlg);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color:#8EA4BA; font-size:11px;"));
    root->addWidget(hint);

    auto *toolRow = new QHBoxLayout;
    toolRow->setSpacing(6);
    auto *applyLiveBtn = new QPushButton(QStringLiteral("套用当前示波通道名称"), &dlg);
    applyLiveBtn->setObjectName(QStringLiteral("dialogApplyLiveChannelNamesBtn"));
    applyLiveBtn->setEnabled(bool(m_liveChannelNameProvider));
    auto *clearAllBtn = new QPushButton(QStringLiteral("全部清空（恢复 CH 号）"), &dlg);
    clearAllBtn->setObjectName(QStringLiteral("dialogClearChannelNamesBtn"));
    toolRow->addWidget(applyLiveBtn);
    toolRow->addWidget(clearAllBtn);
    toolRow->addStretch(1);
    root->addLayout(toolRow);

    auto *scroll = new QScrollArea(&dlg);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::StyledPanel);
    auto *listWidget = new QWidget(scroll);
    auto *grid = new QGridLayout(listWidget);
    grid->setContentsMargins(10, 8, 10, 8);
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(6);
    grid->setColumnStretch(2, 1);

    std::array<QLineEdit *, 32> edits{};
    int row = 0;
    for (int ch = 0; ch < 32; ++ch) {
        if (!(latest.channelMask & (1u << ch))) continue;
        auto *dot = new QLabel(listWidget);
        const QColor col = WaveformModel::defaultColor(ch);
        dot->setPixmap(ScopeIcons::colorSwatch(col, 10).pixmap(10, 10));
        dot->setFixedSize(12, 12);

        auto *chLbl = new QLabel(QStringLiteral("CH%1").arg(ch), listWidget);
        chLbl->setStyleSheet(QStringLiteral(
            "color:#DCE7F3; font-family:\"Consolas\", monospace; font-weight:bold; font-size:12px;"));
        chLbl->setMinimumWidth(38);

        auto *ed = new QLineEdit(listWidget);
        ed->setObjectName(QStringLiteral("replayChNameEdit%1").arg(ch));
        ed->setPlaceholderText(QStringLiteral("默认 CH%1（留空不设别名）").arg(ch));
        const QString cur = latest.channelNames[size_t(ch)].trimmed();
        if (!cur.isEmpty() && cur.compare(QStringLiteral("CH%1").arg(ch), Qt::CaseInsensitive) != 0)
            ed->setText(cur);

        grid->addWidget(dot, row, 0, Qt::AlignVCenter);
        grid->addWidget(chLbl, row, 1, Qt::AlignVCenter);
        grid->addWidget(ed, row, 2);
        edits[size_t(ch)] = ed;
        ++row;
    }
    grid->setRowStretch(row, 1);
    scroll->setWidget(listWidget);
    root->addWidget(scroll, 1);

    connect(applyLiveBtn, &QPushButton::clicked, &dlg, [this, &edits]() {
        if (!m_liveChannelNameProvider) return;
        const auto live = m_liveChannelNameProvider();
        for (int ch = 0; ch < 32; ++ch) {
            if (!edits[size_t(ch)]) continue;
            const QString a = live[size_t(ch)].trimmed();
            if (!a.isEmpty() && a.compare(QStringLiteral("CH%1").arg(ch), Qt::CaseInsensitive) != 0)
                edits[size_t(ch)]->setText(a);
        }
    });
    connect(clearAllBtn, &QPushButton::clicked, &dlg, [&edits]() {
        for (int ch = 0; ch < 32; ++ch) {
            if (edits[size_t(ch)]) edits[size_t(ch)]->clear();
        }
    });

    auto *box = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dlg);
    if (auto *okBtn = box->button(QDialogButtonBox::Save)) {
        okBtn->setText(QStringLiteral("保存"));
        okBtn->setProperty("btnRole", QStringLiteral("primary"));
    }
    if (auto *cancelBtn = box->button(QDialogButtonBox::Cancel))
        cancelBtn->setText(QStringLiteral("取消"));
    connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    root->addWidget(box);

    if (dlg.exec() != QDialog::Accepted) return;

    std::array<QString, 32> updated = latest.channelNames;
    for (int ch = 0; ch < 32; ++ch) {
        if (edits[size_t(ch)]) updated[size_t(ch)] = edits[size_t(ch)]->text().trimmed();
    }
    applyChannelNamesToRecord(latest, updated);
}

void RecordReplayPanel::applyChannelNamesToRecord(const SmbRecordInfo &info,
                                                  const std::array<QString, 32> &names)
{
    std::array<QString, 32> clean{};
    for (int ch = 0; ch < 32; ++ch) {
        const QString t = names[size_t(ch)].trimmed();
        if (!t.isEmpty() && t.compare(QStringLiteral("CH%1").arg(ch), Qt::CaseInsensitive) != 0)
            clean[size_t(ch)] = t;
    }

    QString dirErr;
    bool savedToDir = false;
    const bool http = HttpRangeRecordClient::isHttp(info.directory);
    if (http) {
        auto *save = new QFutureWatcher<QString>(this);
        connect(save, &QFutureWatcher<QString>::finished, this, [this, save]() {
            emit exportStatus(save->result());
            save->deleteLater();
        });
        save->setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(), [info, clean]() {
            QString error;
            bool written = false;
            saveSmbRecordChannelNames(info.directory, info.recordId, clean, &error, &written);
            return written ? QStringLiteral("记录 #%1 通道名称已写入设备").arg(info.recordId)
                           : QStringLiteral("通道名称已缓存，HTTP 写入失败（%1）").arg(error);
        }));
    } else {
        saveSmbRecordChannelNames(info.directory, info.recordId, clean, &dirErr, &savedToDir);
    }

    // 清空该目录的轮次预取缓存，确保后续切轮次读到最新名称
    m_roundPrefetchCache.invalidateDirectory(info.directory);

    for (auto &rec : m_records) {
        if (rec.directory == info.directory)
            rec.channelNames = clean;
    }
    if (m_recordModel)
        m_recordModel->updateRecordChannelNames(info.directory, clean);

    // 线程安全替换所有已打开该记录屏幕的元数据，不重置视窗偏移
    for (auto it = m_screens.begin(); it != m_screens.end(); ++it) {
        auto &scr = it.value();
        if (scr.record && scr.record->info.directory == info.directory) {
            auto copy = std::make_shared<SmbReplayRecording>(*scr.record);
            copy->info.channelNames = clean;
            scr.record = copy;
            if (scr.plot) {
                scr.plot->updateReplayRecordMetadata(copy);
                scr.plot->refreshCursorReadouts();
            }
        }
    }

    if (const auto *sel = currentSelectedRecord()) {
        if (sel->directory == info.directory && !sel->triggerRun)
            populateDetailCard(*sel);
    }

    emit activePlotConfigured();
    emit measurementChanged();

    if (http) return;
    if (savedToDir) {
        emit exportStatus(QStringLiteral("已保存记录 #%1 的通道名称（已写入 channel_names.json）")
                              .arg(info.recordId));
    } else {
        emit exportStatus(QStringLiteral("记录 #%1 目录不可写（%2），通道名称已保存至本机缓存")
                              .arg(info.recordId)
                              .arg(dirErr.isEmpty() ? QStringLiteral("只读共享") : dirErr));
    }
}

void RecordReplayPanel::bindDevice(ScopeDeviceBackend *comm)
{
    m_comm = comm;
    connect(comm, &ScopeDeviceBackend::connectionStateChanged, this, [this]() {
        if (m_deletePending && !m_comm->isLocalBackend() && !m_comm->isConnected()) {
            const QString msg = m_deleteTotal > 1
                ? QStringLiteral("设备连接断开，批量删除已停止（已完成 %1/%2）").arg(m_deleteSucceeded).arg(m_deleteTotal)
                : QStringLiteral("设备连接断开，删除结果待确认");
            finishDeleteQueue(msg);
        } else {
            updateRecordActions();
        }
    });
    connect(comm, &ScopeDeviceBackend::commandResponse, this,
            [this](uint8_t cmd, uint16_t seq, const QByteArray &) {
        if (!m_deletePending || cmd != CMD_DELETE_DATA || seq != m_deleteSeq) return;
        m_roundPrefetchCache.invalidateDirectory(m_deleteDirectory);
        for (auto it = m_screens.begin(); it != m_screens.end(); ++it) {
            if (it->pendingRecord.directory == m_deleteDirectory) {
                it->openId = 0;
                it->pendingRecord = {};
            }
            if (!it->record || it->record->info.directory != m_deleteDirectory) continue;
            it->record.reset();
            it->mask = 0;
            configurePlot(it.key(), true);
        }
        m_records.erase(std::remove_if(m_records.begin(), m_records.end(), [this](const SmbRecordInfo &record) {
            return record.directory == m_deleteDirectory;
        }), m_records.end());
        ++m_deleteSucceeded;
        startNextDelete();
    });
    connect(comm, &ScopeDeviceBackend::commandFailed, this, [this](uint16_t seq, int32_t status) {
        if (!m_deletePending || seq != m_deleteSeq) return;
        const QString reason = status == FRAME_STATUS_BAD_STATE ? QStringLiteral("仍在保存")
            : status == FRAME_STATUS_NO_RECORD ? QStringLiteral("记录不存在")
            : QStringLiteral("状态 %1").arg(status);
        m_deleteFailures.append(QStringLiteral("%1(%2)").arg(m_deleteId).arg(reason));
        startNextDelete();
    });
}

void RecordReplayPanel::setAvailableShares(const QVector<SmbShareEntry> &shares)
{
    m_availableShares = shares;
    rebuildShareMenu();
}

void RecordReplayPanel::addRecentDirectory(const QString &dir)
{
    const QString clean = QDir::toNativeSeparators(QDir::cleanPath(dir));
    if (clean.isEmpty()) return;
    m_recentDirs.removeAll(clean);
    m_recentDirs.prepend(clean);
    while (m_recentDirs.size() > 6) m_recentDirs.removeLast();
    QSettings().setValue(QStringLiteral("replay/recentDirs"), m_recentDirs);
    rebuildShareMenu();
}

void RecordReplayPanel::updateSourceButtonLabel()
{
    if (!m_sharePicker || !m_root) return;
    const QString cur = m_root->text().trimmed();
    const bool http = HttpRangeRecordClient::isHttp(cur);
    m_sourceMode->setCurrentIndex(http ? 1 : (isNetworkPath(cur) || cur.isEmpty() ? 0 : 2));
    m_httpAddress->setVisible(http);
    m_sharePicker->setVisible(!http);
    if (http) {
        m_httpAddress->setText(cur);
        m_httpAddress->setToolTip(cur);
        return;
    }
    if (cur.isEmpty()) {
        m_sharePicker->setText(QStringLiteral("选择记录来源"));
        m_sharePicker->setToolTip(QStringLiteral("选择设备共享目录或本地记录文件夹"));
        return;
    }
    const bool net = isNetworkPath(cur);
    m_sharePicker->setIcon(ScopeIcons::glyph(
        net ? ScopeIcons::Glyph::Server : ScopeIcons::Glyph::Folder,
        net ? QColor(0x38, 0xBD, 0xF8) : QColor(0x34, 0xD3, 0x99), 14));
    QString label = cur;
    if (net) {
        const QString slash = QDir::fromNativeSeparators(cur);
        const QStringList parts = slash.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (parts.size() >= 2)
            label = QStringLiteral("设备共享 · %1 (%2)").arg(parts.at(1), parts.at(0));
    } else {
        const QString leaf = QFileInfo(cur).fileName();
        label = leaf.isEmpty() ? cur : QStringLiteral("本地 · %1").arg(leaf);
    }
    m_sharePicker->setText(label);
    m_sharePicker->setToolTip(QDir::toNativeSeparators(cur));
}

void RecordReplayPanel::rebuildShareMenu()
{
    if (!m_shareMenu) return;
    m_shareMenu->clear();
    if (m_availableShares.isEmpty()) {
        QAction *emptyAct = m_shareMenu->addAction(QStringLiteral("暂未获取设备共享列表"));
        emptyAct->setEnabled(false);
    } else {
        for (const SmbShareEntry &entry : m_availableShares) {
            QString text = entry.name;
            if (entry.isPreferred) text += QStringLiteral("（默认推荐）");
            if (!entry.comment.isEmpty()) text += QStringLiteral(" - %1").arg(entry.comment);
            QAction *act = m_shareMenu->addAction(
                ScopeIcons::glyph(ScopeIcons::Glyph::Server, QColor(0x38, 0xBD, 0xF8), 13), text);
            act->setToolTip(QDir::toNativeSeparators(entry.uncPath));
            const QString target = entry.uncPath;
            connect(act, &QAction::triggered, this, [this, target]() {
                m_autoOpenSingle = false;
                m_autoOpenRound = 0;
                openRoot(target, false, 0);
                emit shareRootSelected(target);
            });
        }
    }
    if (!m_recentDirs.isEmpty()) {
        m_shareMenu->addSeparator();
        QAction *hdr = m_shareMenu->addAction(QStringLiteral("最近本地目录"));
        hdr->setEnabled(false);
        for (const QString &d : m_recentDirs) {
            const QString leaf = QFileInfo(d).fileName();
            QAction *act = m_shareMenu->addAction(
                ScopeIcons::glyph(ScopeIcons::Glyph::Folder, QColor(0x34, 0xD3, 0x99), 13),
                leaf.isEmpty() ? d : QStringLiteral("%1  (%2)").arg(leaf, d));
            connect(act, &QAction::triggered, this, [this, d]() {
                m_autoOpenSingle = false;
                m_autoOpenRound = 0;
                openRoot(d, false, 0);
            });
        }
    }
    m_shareMenu->addSeparator();
    m_shareMenu->addAction(QStringLiteral("浏览本地目录…"), this, [this]() {
        m_browse->click();
    });
    m_shareMenu->addAction(QStringLiteral("重新扫描设备共享目录…"),
                           this, &RecordReplayPanel::requestScanShares);
}

// ============================================================================
// 记录查询 / 选中 / 删除 / 下载
// ============================================================================

const SmbRecordInfo *RecordReplayPanel::currentSelectedRecord() const
{
    if (!m_recordView || !m_recordModel) return nullptr;
    const QModelIndexList sel = m_recordView->selectionModel()
        ? m_recordView->selectionModel()->selectedIndexes() : QModelIndexList{};
    if (sel.size() == 1) return m_recordModel->recordAt(sel.first());
    const QModelIndex cur = m_recordView->currentIndex();
    return m_recordModel->recordAt(cur);
}

QVector<const SmbRecordInfo *> RecordReplayPanel::selectedDeletableRecords() const
{
    QVector<const SmbRecordInfo *> result;
    if (!m_comm || (!m_comm->isLocalBackend() && !m_comm->isConnected()) || m_listReader.isRunning() ||
        m_exportReader.isRunning() || m_deletePending || m_downloadPending ||
        m_listRoot != m_root->text().trimmed() || !m_recordView || !m_recordModel)
        return result;

    QString root = QDir::fromNativeSeparators(m_listRoot);
    while (root.endsWith('/')) root.chop(1);
    QString allowed;
    if (m_comm->isLocalBackend()) {
        allowed = QDir::fromNativeSeparators(QDir::cleanPath(m_comm->localStorageRoot()));
        while (allowed.endsWith('/')) allowed.chop(1);
    } else {
        allowed = QStringLiteral("//%1/WD6522_RECORDS").arg(m_comm->peerAddress().toString());
    }
    if (allowed.isEmpty() || root.compare(allowed, Qt::CaseInsensitive) != 0) return result;

    QSet<QString> seenDirs;
    for (const QModelIndex &idx : m_recordView->selectionModel()->selectedIndexes()) {
        const auto *record = m_recordModel->recordAt(idx);
        if (!record) continue;
        const QString expected = root + '/' + QString::number(record->recordId);
        if (QDir::fromNativeSeparators(record->directory).compare(expected, Qt::CaseInsensitive) != 0)
            continue;
        if (seenDirs.contains(record->directory)) continue;
        seenDirs.insert(record->directory);
        result.append(record);
    }
    return result;
}

QVector<SmbRecordInfo> RecordReplayPanel::selectedDownloadableRecords() const
{
    QVector<SmbRecordInfo> result;
    if (HttpRangeRecordClient::isHttp(m_listRoot)) return result;
    if (m_listReader.isRunning() || m_deletePending || m_listRoot != m_root->text().trimmed() ||
        !m_recordView || !m_recordModel)
        return result;
    QSet<QString> seenDirs;
    for (const QModelIndex &idx : m_recordView->selectionModel()->selectedIndexes()) {
        const auto *record = m_recordModel->recordAt(idx);
        if (!record || seenDirs.contains(record->directory)) continue;
        seenDirs.insert(record->directory);
        result.append(*record);
    }
    return result;
}

void RecordReplayPanel::updateRecordActions()
{
    const QModelIndexList selected = (m_recordView && m_recordView->selectionModel())
        ? m_recordView->selectionModel()->selectedIndexes() : QModelIndexList{};
    const auto *record = currentSelectedRecord();
    const bool singleItem = (selected.size() <= 1 && record != nullptr);
    const bool idle = !m_listReader.isRunning() && !m_deletePending && !m_downloadPending;

    m_open->setEnabled(singleItem && idle && m_listRoot == m_root->text().trimmed());

    const int dlCount = m_downloadPending ? 0 : selectedDownloadableRecords().size();
    if (m_downloadPending) {
        m_download->setText(QStringLiteral("取消"));
        m_download->setEnabled(true);
    } else {
        m_download->setText(dlCount > 1 ? QStringLiteral("下载(%1)").arg(dlCount) : QStringLiteral("下载…"));
        m_download->setEnabled(dlCount > 0 && !m_exportReader.isRunning());
    }

    const int delCount = selectedDeletableRecords().size();
    m_delete->setText(delCount > 1 ? QStringLiteral("删除(%1)").arg(delCount) : QStringLiteral("删除"));
    m_delete->setEnabled(delCount > 0);

    const bool hasOpenRec = (m_waveform && m_waveform->replayRecord() != nullptr);
    const bool hasAnyTarget = hasOpenRec || (record != nullptr);
    if (m_continuityBtn) m_continuityBtn->setEnabled(hasOpenRec);
    if (m_detailChannelNamesBtn) m_detailChannelNamesBtn->setEnabled(hasAnyTarget);
    if (m_hdrChannelNamesBtn) m_hdrChannelNamesBtn->setEnabled(hasOpenRec);
    if (m_actExportCsv) m_actExportCsv->setEnabled(hasOpenRec && !m_exportReader.isRunning());
    if (m_actExportTdms) m_actExportTdms->setEnabled(hasOpenRec && !m_exportReader.isRunning());
    if (m_actExportBin) m_actExportBin->setEnabled(hasOpenRec && !m_exportReader.isRunning());
    if (m_actEditChannelNames) m_actEditChannelNames->setEnabled(hasAnyTarget);
    if (m_actApplyLiveChannelNames) m_actApplyLiveChannelNames->setEnabled(hasAnyTarget && bool(m_liveChannelNameProvider));
    if (m_actContinuity) m_actContinuity->setEnabled(hasOpenRec);

    m_sourceMode->setEnabled(!m_deletePending && !m_downloadPending);
    m_refresh->setEnabled(idle);
    m_browse->setEnabled(idle);
    if (m_sharePicker) m_sharePicker->setEnabled(idle);
}

void RecordReplayPanel::deleteSelectedRecords()
{
    const auto targets = selectedDeletableRecords();
    if (targets.isEmpty()) return;
    const bool isLocal = m_comm && m_comm->isLocalBackend();
    const auto device = m_comm->peerAddress();
    const QString targetName = isLocal ? QStringLiteral("本机存储") : device.toString();

    QString prompt;
    if (targets.size() == 1) {
        const auto *record = targets.first();
        const QString detail = record->triggerRun
            ? QStringLiteral("，包括其中的全部 %1 轮触发波形").arg(record->completedRounds) : QString();
        prompt = QStringLiteral("永久删除 %1 上的测试 #%2%3？")
            .arg(targetName).arg(record->recordId).arg(detail);
    } else {
        QStringList ids;
        for (int i = 0; i < qMin(8, targets.size()); ++i)
            ids.append(QStringLiteral("#%1").arg(targets.at(i)->recordId));
        QString idList = ids.join(QStringLiteral("、"));
        if (targets.size() > 8) idList += QStringLiteral(" 等共 %1 条").arg(targets.size());
        prompt = QStringLiteral("永久删除 %1 上选中的 %2 条设备记录（%3）？")
            .arg(targetName).arg(targets.size()).arg(idList);
    }

    if (QMessageBox::question(this, QStringLiteral("删除设备记录"), prompt,
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;

    const auto confirmed = selectedDeletableRecords();
    if (confirmed.isEmpty() || !m_comm || (!isLocal && (!m_comm->isConnected() || m_comm->peerAddress() != device)))
        return;

    m_deleteQueue.clear();
    m_deleteQueue.reserve(confirmed.size());
    for (const auto *rec : confirmed)
        m_deleteQueue.append({rec->recordId, rec->directory});
    m_deleteTotal = m_deleteQueue.size();
    m_deleteSucceeded = 0;
    m_deleteFailures.clear();
    startNextDelete();
}

void RecordReplayPanel::startNextDelete()
{
    if (m_deleteQueue.isEmpty()) {
        finishDeleteQueue();
        return;
    }
    if (!m_comm || (!m_comm->isLocalBackend() && !m_comm->isConnected())) {
        finishDeleteQueue(QStringLiteral("设备连接断开，删除未完成"));
        return;
    }
    const DeleteTarget next = m_deleteQueue.takeFirst();
    m_deletePending = true;
    m_deleteId = next.id;
    m_deleteDirectory = next.directory;
    m_deleteSeq = m_comm->sendDeleteRecord(next.id);
    updateRecordActions();
    emit exportStatus(QStringLiteral("正在删除设备记录 #%1…").arg(next.id));
}

void RecordReplayPanel::finishDeleteQueue(const QString &abortMessage)
{
    m_deletePending = false;
    m_deleteQueue.clear();
    populateRecords();
    updateActiveScreen();
    refreshStorageInfo();
    emit storageInfoChanged();
    updateRecordActions();
    if (!abortMessage.isEmpty()) {
        m_recordStatus->setText(abortMessage);
        emit exportStatus(abortMessage);
        return;
    }
    QString msg;
    if (m_deleteTotal == 1) {
        msg = m_deleteFailures.isEmpty()
            ? QStringLiteral("设备记录 #%1 已删除").arg(m_deleteId)
            : QStringLiteral("删除未确认：%1").arg(m_deleteFailures.first());
    } else if (m_deleteTotal > 1) {
        msg = m_deleteFailures.isEmpty()
            ? QStringLiteral("已批量删除 %1 条设备记录").arg(m_deleteSucceeded)
            : QStringLiteral("批量删除完成：成功 %1 / %2，失败：%3")
                  .arg(m_deleteSucceeded).arg(m_deleteTotal)
                  .arg(m_deleteFailures.mid(0, 4).join(QStringLiteral("；")));
    }
    m_recordStatus->setText(msg);
    if (!msg.isEmpty()) emit exportStatus(msg);
}

void RecordReplayPanel::downloadSelectedRecords()
{
    const auto records = selectedDownloadableRecords();
    if (records.isEmpty() || m_downloadPending) return;

    QSettings settings;
    const QString initialDir = settings.value(QStringLiteral("replay/lastDownloadDir"),
                                              QDir::homePath()).toString();
    const QString destDir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("选择本地保存目录（共 %1 条记录）").arg(records.size()), initialDir);
    if (destDir.isEmpty()) return;

    QStringList existingIds;
    for (const SmbRecordInfo &rec : records) {
        if (QDir(destDir).exists(QString::number(rec.recordId)))
            existingIds.append(QString::number(rec.recordId));
    }
    if (!existingIds.isEmpty()) {
        const QString preview = existingIds.mid(0, 8).join(QStringLiteral("、")) +
            (existingIds.size() > 8 ? QStringLiteral(" 等") : QString());
        if (QMessageBox::question(this, QStringLiteral("确认覆盖本地目录"),
                QStringLiteral("目标目录下已存在记录文件夹 %1，是否覆盖更新其中的文件？").arg(preview),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) != QMessageBox::Yes)
            return;
    }

    settings.setValue(QStringLiteral("replay/lastDownloadDir"), destDir);
    startDownloadToDirectory(records, destDir);
}

void RecordReplayPanel::startDownloadToDirectory(const QVector<SmbRecordInfo> &records, const QString &destRoot)
{
    if (records.isEmpty() || m_downloadPending || destRoot.trimmed().isEmpty()) return;
    m_downloadPending = true;
    m_lastDownloadDir = QDir::cleanPath(destRoot);
    if (m_actOpenDownloaded) m_actOpenDownloaded->setVisible(false);
    m_downloadCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_downloadCancel;

    m_downloadProgress->setValue(0);
    m_downloadProgress->setFormat(QStringLiteral("准备下载…"));
    m_downloadProgress->show();
    m_recordStatus->setText(QStringLiteral("正在准备下载 %1 条记录…").arg(records.size()));
    updateRecordActions();

    QPointer<RecordReplayPanel> self(this);
    m_downloadReader.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                                 [records, destRoot, cancel, self]() {
        return downloadSmbRecords(records, destRoot, cancel.get(),
            [self](const SmbDownloadProgress &p) {
                if (!self) return;
                QMetaObject::invokeMethod(self, [self, p]() {
                    if (!self || !self->m_downloadPending) return;
                    const int pct = p.totalBytes > 0
                        ? qBound(0, int(p.copiedBytes * 100ULL / p.totalBytes), 100) : 0;
                    self->m_downloadProgress->setValue(pct);
                    self->m_downloadProgress->setFormat(QStringLiteral("%1% · %2 / %3")
                        .arg(pct).arg(formatStorageBytes(p.copiedBytes), formatStorageBytes(p.totalBytes)));
                }, Qt::QueuedConnection);
            });
    }));
}

void RecordReplayPanel::cancelDownload()
{
    if (!m_downloadPending || !m_downloadCancel) return;
    m_downloadCancel->store(true, std::memory_order_relaxed);
    m_recordStatus->setText(QStringLiteral("正在取消下载…"));
}

// ============================================================================
// 绑定波形区 / 时间轴 / 打开根目录
// ============================================================================

void RecordReplayPanel::bindPlot(WaveformWidget *plot)
{
    m_waveform = plot;
    if (!m_replayMode || !m_area) return;
    for (int i = 0; i < m_area->count(); ++i) configurePlot(i, false);
    syncRecordSelection();
    updateActiveScreen();
}

void RecordReplayPanel::bindArea(PlotArea *area)
{
    m_area = area;
    connect(area, &PlotArea::activeChanged, this, &RecordReplayPanel::bindPlot);
}

void RecordReplayPanel::bindTimelineBar(ReplayTimelineBar *bar)
{
    if (m_timelineBar == bar) return;
    m_timelineBar = bar;
    if (!m_timelineBar) return;
    connect(m_timelineBar, &ReplayTimelineBar::viewStartRequested, this, [this](double startFromStartMs) {
        if (!m_replayMode || !m_waveform) return;
        const auto *record = m_waveform->replayRecord();
        if (!record || record->info.sampleRate == 0) return;
        const double durationMs = double(record->totalPoints) * 1000.0 / double(record->info.sampleRate);
        const double winMs = m_waveform->timeScaleMs() * 10.0;
        const double maxOffset = qMax(0.0, durationMs - winMs);
        const double targetOffset = qBound(0.0, durationMs - (startFromStartMs + winMs), maxOffset);
        m_waveform->setTimeOffsetMs(targetOffset);
    });
    connect(m_timelineBar, &ReplayTimelineBar::fitFullRequested, this, [this]() {
        if (!m_replayMode || !m_waveform || !m_waveform->replayRecord()) return;
        m_waveform->fitReplayToWindow();
    });
    connect(m_timelineBar, &ReplayTimelineBar::roundRequested, this, [this](quint32 round) {
        if (!m_replayMode) return;
        openRoundForActiveScreen(round);
    });
    connect(m_timelineBar, &ReplayTimelineBar::onlyEdgeFilterChanged, this, [this](bool onlyEdge) {
        const int targetIdx = onlyEdge ? RoundTableModel::EventEdge : RoundTableModel::EventAll;
        if (m_roundEventBtns[targetIdx]) m_roundEventBtns[targetIdx]->setChecked(true);
        if (m_roundEventFilter) {
            const QSignalBlocker blk(m_roundEventFilter);
            m_roundEventFilter->setCurrentIndex(targetIdx);
        }
        if (m_roundModel) {
            m_roundModel->setEventFilter(static_cast<RoundTableModel::EventFilter>(targetIdx));
            updateRoundFilterChipTexts();
        }
    });
    syncTimelineBar();
}

void RecordReplayPanel::openRoundForActiveScreen(quint32 round)
{
    if (!m_replayMode || !m_waveform || !m_area || round == 0) return;
    const auto *active = m_waveform->replayRecord();
    if (!active || !active->info.triggerRun) return;
    if (active->round == round) return;
    m_lastBrowseDirection = (round >= active->round) ? +1 : -1;
    openRecordDirect(active->info, round);
}

void RecordReplayPanel::setMeasurementRange(int range)
{
    m_measureRange = range;
    updateWindowRequest();
}

void RecordReplayPanel::setMeasurementCursors(const CursorRef &startRef, const CursorRef &endRef)
{
    if (m_measureCursorStart == startRef && m_measureCursorEnd == endRef) return;
    m_measureCursorStart = startRef;
    m_measureCursorEnd = endRef;
    if (m_measureRange == int(WaveformWidget::MeasureRange::Cursors))
        updateWindowRequest();
}

SmbChannelMeasurement RecordReplayPanel::channelMeasurement(int ch) const
{
    return m_measurements.value(ch);
}

void RecordReplayPanel::openRoot(const QString &root, bool autoOpenSingle, quint32 autoRound)
{
    m_replayMode = true;
    m_autoOpenSingle = autoOpenSingle;
    m_autoOpenRound = autoRound;
    if (m_actOpenDownloaded) m_actOpenDownloaded->setVisible(false);
    bindPlot(m_area->activeWidget());
    m_root->setText(HttpRangeRecordClient::isHttp(root) ? root : QDir::toNativeSeparators(root));
    if (!isNetworkPath(root)) addRecentDirectory(root);
    updateSourceButtonLabel();
    refreshRecords();
}

void RecordReplayPanel::closeRecord()
{
    if (m_timelineBar) m_timelineBar->stopAutoPlay();
    setAbsoluteTimeMode(false);
    if (m_absTimeBtn) m_absTimeBtn->setEnabled(false);
    m_replayMode = false;
    m_autoOpenSingle = false;
    m_autoOpenRound = 0;
    m_screens.clear();
    m_windowTimer.stop();
    m_measureTimer.stop();
    m_roundDebounceTimer.stop();
    cancelRoundPrefetch();
    m_roundPrefetchCache.clear();
    if (m_recordOpenCancel) m_recordOpenCancel->store(true, std::memory_order_relaxed);
    if (m_windowCancel) m_windowCancel->store(true, std::memory_order_relaxed);
    if (m_measureCancel) m_measureCancel->store(true, std::memory_order_relaxed);
    cancelRoundMetaTasks();
    m_measureRequest = {};
    m_loadedMeasurement = {};
    m_measurements.clear();
    if (m_area) {
        for (auto *plot : m_area->widgets()) plot->setReplayRecord({}, false);
    }
    if (m_timelineBar) m_timelineBar->clear();
    syncLoadedRecordBadges();
    updateScreenHeaderBar();
}

// ============================================================================
// 记录扫描、容量条与卡片模型更新
// ============================================================================

void RecordReplayPanel::refreshRecords()
{
    if (m_listReader.isRunning() || m_deletePending) return;
    const QString root = m_root->text().trimmed();
    if (root.isEmpty()) return;
    ++m_treeRevision;
    m_records.clear();
    if (m_recordModel) m_recordModel->setRecords({});
    if (m_roundModel) m_roundModel->clear();
    m_contextRecordDir.clear();
    m_contextStack->setCurrentIndex(2);
    cancelRoundMetaTasks();
    cancelRoundPrefetch();
    m_roundPrefetchCache.clear();
    m_roundMetaCache.clear();
    m_listRoot = root;
    m_recordStatus->setText(QStringLiteral("正在读取记录列表…"));
    m_listReader.setFuture(QtConcurrent::run(ScopeThreadPools::replayIoPool(),
                                             [root]() {
        RecordListResult result;
        result.records = listSmbRecords(root, &result.error);
        return result;
    }));
    refreshStorageInfo();
    updateRecordActions();
}

void RecordReplayPanel::refreshStorageInfo()
{
    if (m_storageReader.isRunning()) return;
    const QString root = m_root->text().trimmed();
    if (root.isEmpty()) {
        updateStorageLabel({});
        return;
    }
    m_storageRoot = root;
    m_storageReader.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                                [root]() { return readSmbStorageInfo(root); }));
}

void RecordReplayPanel::updateStorageLabel(const SmbStorageInfo &info)
{
    m_lastStorageInfo = info;
    if (!m_storageLabel || !m_storageBar) return;
    if (!info.valid) {
        m_storageBar->setValue(0);
        if (!isNetworkPath(m_storageRoot)) {
            m_storageLabel->setText(QStringLiteral("本地记录目录 · 离线回放"));
            m_storageLabel->setStyleSheet(QStringLiteral("color:#7DD3FC; font-size:11px; background:transparent;"));
            m_storageLabel->setToolTip(QDir::toNativeSeparators(m_storageRoot));
        } else {
            m_storageLabel->setText(QStringLiteral("设备存储容量：不可用"));
            m_storageLabel->setStyleSheet(QStringLiteral("color:#64748B; font-size:11px; background:transparent;"));
            m_storageLabel->setToolTip(info.error);
        }
        return;
    }
    const double usedPct = info.totalBytes > 0
        ? qBound(0.0, double(info.usedBytes) * 100.0 / double(info.totalBytes), 100.0) : 0.0;
    m_storageBar->setValue(qRound(usedPct * 10.0));

    const char *barCol = info.usableBytes < (512ULL << 20) ? "#F87171"
        : info.usableBytes < (2048ULL << 20) ? "#FBBF24" : "#34D399";
    m_storageBar->setStyleSheet(QStringLiteral(
        "QProgressBar { background:#131E2D; border:none; border-radius:2px; }"
        "QProgressBar::chunk { background:%1; border-radius:2px; }").arg(QLatin1String(barCol)));

    m_storageLabel->setText(QStringLiteral("可录 %1 / 总 %2 · 已用 %3%")
        .arg(formatStorageBytes(info.usableBytes), formatStorageBytes(info.totalBytes))
        .arg(usedPct, 0, 'f', 1));
    m_storageLabel->setStyleSheet(QStringLiteral(
        "color:%1; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:11px; background:transparent;")
        .arg(QLatin1String(barCol)));
    m_storageLabel->setToolTip(QStringLiteral("共享目录：%1\n总容量：%2\n已用：%3\n磁盘剩余：%4\n保护预留：%5\n可录剩余：%6")
        .arg(info.shareRoot, formatStorageBytes(info.totalBytes), formatStorageBytes(info.usedBytes),
             formatStorageBytes(info.freeBytes), formatStorageBytes(info.reserveBytes),
             formatStorageBytes(info.usableBytes)));
}

void RecordReplayPanel::updateFilterChipTexts()
{
    if (!m_recordModel) return;
    static const char *kNames[RecordListModel::FilterCount] = {"全部", "触发", "单次", "连续", "⚠"};
    for (int i = 0; i < RecordListModel::FilterCount; ++i) {
        if (!m_typeFilterBtns[i]) continue;
        const int cnt = m_recordModel->filterBadgeCount(static_cast<RecordListModel::FilterType>(i));
        m_typeFilterBtns[i]->setText(cnt > 0
            ? QStringLiteral("%1 %2").arg(QString::fromUtf8(kNames[i])).arg(cnt)
            : QString::fromUtf8(kNames[i]));
    }
}

void RecordReplayPanel::updateRoundFilterChipTexts()
{
    if (!m_roundModel) return;
    static const char *kNames[RoundTableModel::EventFilterCount] = {"全部", "边沿", "自动", "强制"};
    for (int i = 0; i < RoundTableModel::EventFilterCount; ++i) {
        if (!m_roundEventBtns[i]) continue;
        const int cnt = m_roundModel->eventCount(static_cast<RoundTableModel::EventFilter>(i));
        m_roundEventBtns[i]->setText(cnt > 0
            ? QStringLiteral("%1 %2").arg(QString::fromUtf8(kNames[i])).arg(cnt)
            : QString::fromUtf8(kNames[i]));
    }
}

void RecordReplayPanel::populateRecords()
{
    ++m_treeRevision;
    if (m_recordModel) {
        m_recordModel->setRecords(m_records);
        updateFilterChipTexts();
        syncLoadedRecordBadges();
    }

    const bool wantAutoOpen = m_autoOpenSingle;
    const quint32 targetRound = m_autoOpenRound;
    m_autoOpenSingle = false;
    m_autoOpenRound = 0;

    if (m_recordModel && m_recordView) {
        const QModelIndex first = m_recordModel->firstRecordIndex();
        if (first.isValid()) {
            m_recordView->setCurrentIndex(first);
            m_recordView->selectionModel()->select(first, QItemSelectionModel::ClearAndSelect);
        }
    }

    syncRecordSelection();
    updateRecordActions();

    if (wantAutoOpen && m_records.size() == 1 && m_waveform) {
        const auto &info = m_records.first();
        if (!info.triggerRun || targetRound > 0) {
            openRecordDirect(info, info.triggerRun ? targetRound : 0);
            return;
        }
        showContextPaneForRecord(&info);
        return;
    }
    onRecordSelectionChanged();
}

void RecordReplayPanel::onRecordSelectionChanged()
{
    const QModelIndexList sel = (m_recordView && m_recordView->selectionModel())
        ? m_recordView->selectionModel()->selectedIndexes() : QModelIndexList{};
    if (sel.size() > 1) {
        m_recordStatus->setText(QStringLiteral("已选中 %1 条记录，可批量下载或删除").arg(sel.size()));
        m_contextStack->setCurrentIndex(2);
        m_contextEmptyLbl->setText(QStringLiteral("已批量选中 %1 条记录\n可使用底部「下载」或「删除」").arg(sel.size()));
        updateRecordActions();
        return;
    }
    const auto *info = currentSelectedRecord();
    showContextPaneForRecord(info);
    updateRecordActions();
}

void RecordReplayPanel::showContextPaneForRecord(const SmbRecordInfo *info)
{
    if (!info) {
        m_contextRecordDir.clear();
        m_contextEmptyLbl->setText(QStringLiteral("在上方列表选择一条记录\n查看触发轮次或记录详情"));
        m_contextStack->setCurrentIndex(2);
        return;
    }

    if (info->triggerRun) {
        m_contextStack->setCurrentIndex(0);
        const bool sameRecord = (m_contextRecordDir == info->directory);
        m_contextRecordDir = info->directory;
        const auto cacheIt = m_roundMetaCache.constFind(info->directory);
        if (cacheIt != m_roundMetaCache.cend() && cacheIt->rounds) {
            m_roundPaneTitle->setText(QStringLiteral("#%1 触发轮次 (%2)")
                .arg(info->recordId).arg(QLocale().toString(cacheIt->rounds->size())));
            m_roundModel->setRecordContext(*info, cacheIt->rounds, cacheIt->allMetadataLoaded);
            if (m_waveform && m_waveform->replayRecord() &&
                m_waveform->replayRecord()->info.directory == info->directory) {
                m_roundModel->setActiveRound(m_waveform->replayRecord()->round);
            }
            updateRoundFilterChipTexts();
            if (!cacheIt->allMetadataLoaded) {
                startBackgroundFallbackIndex(*info);
            } else {
                m_indexProgressBar->hide();
            }
        } else if (!sameRecord || !m_roundMetaLoading.contains(info->directory)) {
            m_roundPaneTitle->setText(QStringLiteral("#%1 正在载入轮次…").arg(info->recordId));
            m_roundModel->clear();
            updateRoundFilterChipTexts();
            m_indexProgressBar->hide();
            ensureRoundMetasLoaded(*info);
        }
    } else {
        m_contextRecordDir = info->directory;
        populateDetailCard(*info);
        m_contextStack->setCurrentIndex(1);
    }
}

void RecordReplayPanel::populateDetailCard(const SmbRecordInfo &info)
{
    m_detailTitleLbl->setText(QStringLiteral("测试 #%1 · %2").arg(info.recordId).arg(recordType(info)));

    QString intTxt = QStringLiteral("● 完整");
    QString intCol = QStringLiteral("#34D399");
    if (info.fifoOverflows > 0) {
        intTxt = QStringLiteral("⚠ 丢点 (%1)").arg(info.fifoOverflows);
        intCol = QStringLiteral("#F87171");
    } else if (info.hasEffectiveRateShortfall()) {
        intTxt = QStringLiteral("⚠ 速率偏低");
        intCol = QStringLiteral("#FBBF24");
    } else if (!info.finalized || info.endStatus != FRAME_STATUS_OK) {
        intTxt = QStringLiteral("⚠ %1").arg(recordState(info));
        intCol = QStringLiteral("#FBBF24");
    }
    m_detailIntegrityLbl->setText(intTxt);
    m_detailIntegrityLbl->setStyleSheet(QStringLiteral("color:%1; font-size:11px; font-weight:bold; background:transparent;").arg(intCol));

    QStringList lines;
    lines << QStringLiteral("开始时刻：%1 (%2)")
                 .arg(formatDisplayDateTime(info.startUtc, QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                      displayTimeZoneShortLabel());
    if (!info.boardModel.isEmpty())
        lines << QStringLiteral("硬件板卡：%1").arg(info.boardModel);
    lines << QStringLiteral("标称采样率：%1")
                 .arg(ScopeDsp::formatSiValue(double(info.sampleRate), QStringLiteral("S/s"), 4));
    if (info.actualSampleRateHz > 0.0) {
        lines << QStringLiteral("实测采样率：%1")
                     .arg(ScopeDsp::formatSiValue(info.actualSampleRateHz, QStringLiteral("S/s"), 4));
    }

    QStringList chs;
    for (quint32 m = info.channelMask; m; m &= m - 1) {
        const int ch = qCountTrailingZeroBits(m);
        chs << formatSmbChannelLabel(ch, info.channelNames[size_t(ch)]);
    }
    lines << QStringLiteral("采集通道 (%1)：%2").arg(chs.size()).arg(chs.join(QStringLiteral("，")));

    if (info.finite) {
        lines << QStringLiteral("单次点数：%1 点/路").arg(QLocale().toString(info.configuredPoints));
        if (info.channelTrigger) {
            const QString edge = info.triggerEdge == 1 ? QStringLiteral("下降沿")
                               : info.triggerEdge == 2 ? QStringLiteral("上升沿") : QStringLiteral("边沿");
            const QString trigChLabel = (info.triggerChannel >= 0 && info.triggerChannel < 32)
                ? formatSmbChannelLabel(info.triggerChannel, info.channelNames[size_t(info.triggerChannel)])
                : QStringLiteral("CH%1").arg(info.triggerChannel);
            lines << QStringLiteral("触发条件：%1 %2 @ %3 V")
                         .arg(trigChLabel, edge)
                         .arg(double(info.triggerLevelUv) / 1e6, 0, 'g', 4);
        } else {
            lines << QStringLiteral("触发条件：软件触发");
        }
    }
    if (!info.timeSource.isEmpty())
        lines << QStringLiteral("时间源：%1").arg(formatTimeSourceLabel(info.timeSource, info.syncUncertaintyNs));

    if (info.fifoOverflows > 0)
        lines << QStringLiteral("\n⚠ 录盘期间发生 %1 次 FIFO 溢出，建议执行波形连续性检测。").arg(info.fifoOverflows);
    else if (info.hasEffectiveRateShortfall())
        lines << QStringLiteral("\n⚠ 实测有效采样率低于标称值，建议执行波形连续性检测。");

    m_detailBodyLbl->setText(lines.join(QLatin1Char('\n')));
}

void RecordReplayPanel::showRecordContextMenu(const QPoint &pos)
{
    if (!m_recordView || !m_recordModel) return;
    const QModelIndex idx = m_recordView->indexAt(pos);
    const SmbRecordInfo *info = m_recordModel->recordAt(idx);
    if (!info) return;
    if (!m_recordView->selectionModel()->isSelected(idx)) {
        m_recordView->setCurrentIndex(idx);
        m_recordView->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect);
    }

    QMenu menu(this);
    menu.addAction(QStringLiteral("在当前屏打开"), this, &RecordReplayPanel::openSelectedRecord);
    if (!HttpRangeRecordClient::isHttp(info->directory))
        menu.addAction(QStringLiteral("下载到本地…"), this, &RecordReplayPanel::downloadSelectedRecords);
    menu.addSeparator();
    const SmbRecordInfo targetInfo = *info;
    menu.addAction(QStringLiteral("编辑通道名称…"), this, [this, targetInfo]() {
        editChannelNamesForRecord(targetInfo);
    });
    if (m_liveChannelNameProvider) {
        menu.addAction(QStringLiteral("套用当前示波通道名称"), this, [this, targetInfo]() {
            applyLiveChannelNamesToRecord(targetInfo);
        });
    }
    menu.addSeparator();
    const QString dirPath = HttpRangeRecordClient::isHttp(info->directory) ? info->directory
                                                                         : QDir::toNativeSeparators(info->directory);
    menu.addAction(QStringLiteral("复制记录目录路径"), this, [dirPath, this]() {
        if (QClipboard *cb = QApplication::clipboard()) cb->setText(dirPath);
        emit exportStatus(QStringLiteral("已复制路径：%1").arg(dirPath));
    });
    if (m_waveform && m_waveform->replayRecord() && m_waveform->replayRecord()->info.directory == info->directory) {
        menu.addAction(QStringLiteral("波形连续性检测…"), this, &RecordReplayPanel::continuityCheckRequested);
    }
    const auto deletable = selectedDeletableRecords();
    if (!deletable.isEmpty()) {
        menu.addSeparator();
        menu.addAction(QStringLiteral("删除设备记录"), this, &RecordReplayPanel::deleteSelectedRecords);
    }
    menu.exec(m_recordView->viewport()->mapToGlobal(pos));
}

// ============================================================================
// 轮次索引加载 + 4 线程客户端回退 + 64 MiB LRU ±8 轮预取
// ============================================================================

void RecordReplayPanel::cancelRoundMetaTasks()
{
    if (m_roundMetaCancel)
        m_roundMetaCancel->store(true, std::memory_order_relaxed);
    m_roundMetaCancel = std::make_shared<std::atomic_bool>(false);
    m_roundMetaLoading.clear();
    m_fallbackIndexing.clear();
    if (m_indexProgressBar) m_indexProgressBar->hide();
}

void RecordReplayPanel::cancelRoundPrefetch()
{
    if (m_prefetchCancel)
        m_prefetchCancel->store(true, std::memory_order_relaxed);
    m_prefetchCancel.reset();
}

void RecordReplayPanel::mergeSingleRoundMeta(const QString &dir, const SmbRoundMeta &meta)
{
    if (!meta.valid || meta.round == 0) return;
    auto cacheIt = m_roundMetaCache.find(dir);
    if (cacheIt == m_roundMetaCache.end() || !cacheIt->rounds) return;
    auto &vec = *cacheIt->rounds;
    const auto it = std::lower_bound(vec.begin(), vec.end(), meta.round,
        [](const SmbRoundMeta &a, quint32 r) { return a.round < r; });
    if (it == vec.end() || it->round != meta.round) return;
    if (it->valid && it->triggerEvent == meta.triggerEvent && it->triggerEpochNs == meta.triggerEpochNs)
        return;
    *it = meta;
    ++cacheIt->version;
    if (m_contextRecordDir == dir && m_roundModel) {
        m_roundModel->notifyRoundUpdated(meta.round);
        updateRoundFilterChipTexts();
    }
}

void RecordReplayPanel::ensureRoundMetasLoaded(const SmbRecordInfo &info)
{
    if (!info.triggerRun || info.directory.isEmpty()) return;
    if (m_roundMetaCache.contains(info.directory) || m_roundMetaLoading.contains(info.directory))
        return;

    if (!m_roundMetaCancel) m_roundMetaCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_roundMetaCancel;
    m_roundMetaLoading.insert(info.directory);
    const QString dir = info.directory;
    const quint64 revision = m_treeRevision;
    auto *reader = new QFutureWatcher<SmbRoundIndexLoadResult>(this);
    m_roundMetaWatchers.append(reader);

    connect(reader, &QFutureWatcher<SmbRoundIndexLoadResult>::finished, this,
            [this, reader, dir, revision, info, cancel]() {
        m_roundMetaWatchers.removeOne(reader);
        auto loaded = reader->result();
        reader->deleteLater();
        m_roundMetaLoading.remove(dir);
        if (revision != m_treeRevision || (cancel && cancel->load(std::memory_order_relaxed)))
            return;

        RoundCacheEntry entry;
        entry.rounds = std::make_shared<QVector<SmbRoundMeta>>(std::move(loaded.rounds));
        entry.fromIndexFile = loaded.fromIndexFile;
        entry.allMetadataLoaded = loaded.allMetadataLoaded;
        entry.version = 1;

        for (auto it = m_screens.cbegin(); it != m_screens.cend(); ++it) {
            if (!it->record || it->record->info.directory != dir || !it->record->roundMeta.valid) continue;
            auto &vec = *entry.rounds;
            const auto pos = std::lower_bound(vec.begin(), vec.end(), it->record->roundMeta.round,
                [](const SmbRoundMeta &a, quint32 r) { return a.round < r; });
            if (pos != vec.end() && pos->round == it->record->roundMeta.round && !pos->valid)
                *pos = it->record->roundMeta;
        }
        m_roundMetaCache.insert(dir, entry);
        if (m_recordModel)
            m_recordModel->setRoundCountOverride(dir, entry.rounds->size());

        if (m_contextRecordDir == dir) {
            showContextPaneForRecord(&info);
        }
        syncRecordSelection();
        syncTimelineBar();
        if (!entry.allMetadataLoaded && entry.rounds && !entry.rounds->isEmpty()) {
            startBackgroundFallbackIndex(info);
        }
    });

    const auto record = info;
    reader->setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(), [record, cancel]() {
        return loadSmbTriggerRoundList(record, kRoundEagerMetaThreshold, cancel.get());
    }));
}

void RecordReplayPanel::startBackgroundFallbackIndex(const SmbRecordInfo &info)
{
    if (!info.triggerRun || info.directory.isEmpty()) return;
    const QString dir = info.directory;
    if (m_fallbackIndexing.contains(dir)) return;
    const auto cacheIt = m_roundMetaCache.constFind(dir);
    if (cacheIt != m_roundMetaCache.cend() && cacheIt->allMetadataLoaded) return;

    if (!m_roundMetaCancel) m_roundMetaCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_roundMetaCancel;
    const quint64 revision = m_treeRevision;
    m_fallbackIndexing.insert(dir);

    if (m_contextRecordDir == dir && m_indexProgressBar) {
        m_indexProgressBar->setValue(0);
        m_indexProgressBar->setFormat(QStringLiteral("后台构建索引中…"));
        m_indexProgressBar->show();
    }

    auto *watcher = new QFutureWatcher<SmbRoundIndexLoadResult>(this);
    m_roundMetaWatchers.append(watcher);
    QPointer<RecordReplayPanel> self(this);

    connect(watcher, &QFutureWatcher<SmbRoundIndexLoadResult>::finished, this,
            [this, watcher, dir, revision, info, cancel]() {
        m_roundMetaWatchers.removeOne(watcher);
        auto built = watcher->result();
        watcher->deleteLater();
        m_fallbackIndexing.remove(dir);
        if (m_contextRecordDir == dir && m_indexProgressBar)
            m_indexProgressBar->hide();
        if (revision != m_treeRevision || (cancel && cancel->load(std::memory_order_relaxed)))
            return;
        if (built.rounds.isEmpty()) return;

        RoundCacheEntry entry;
        entry.rounds = std::make_shared<QVector<SmbRoundMeta>>(std::move(built.rounds));
        entry.fromIndexFile = built.fromIndexFile;
        entry.allMetadataLoaded = built.allMetadataLoaded;
        entry.version = m_roundMetaCache.value(dir).version + 1;
        m_roundMetaCache.insert(dir, entry);
        if (m_recordModel)
            m_recordModel->setRoundCountOverride(dir, entry.rounds->size());
        if (m_contextRecordDir == dir)
            showContextPaneForRecord(&info);
        syncTimelineBar();
    });

    watcher->setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(), [info, dir, cancel, self]() {
        return buildSmbRoundsIndexFallback(info, cancel.get(), [self, dir](int done, int total) {
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, dir, done, total]() {
                if (!self || self->m_contextRecordDir != dir || !self->m_indexProgressBar) return;
                const int pct = total > 0 ? qBound(0, done * 100 / total, 100) : 0;
                self->m_indexProgressBar->setValue(pct);
                self->m_indexProgressBar->setFormat(
                    QStringLiteral("后台索引 %1% (%2/%3)").arg(pct).arg(done).arg(total));
                self->m_indexProgressBar->show();
            }, Qt::QueuedConnection);
        });
    }));
}

void RecordReplayPanel::scheduleRoundPrefetch(const SmbRecordInfo &info, quint32 centerRound, quint32 mask)
{
    if (!m_replayMode || !info.triggerRun || centerRound == 0 || !mask) return;
    cancelRoundPrefetch();

    // 构建方向优先的 ±8 轮候选列表（按当前浏览方向与仅边沿过滤排序）
    QVector<quint32> candidates;
    candidates.reserve(kPrefetchRadius * 2);
    const auto cacheIt = m_roundMetaCache.constFind(info.directory);
    const bool onlyEdge = (m_timelineBar && m_timelineBar->onlyEdgeFilter()) ||
                          (m_roundModel && m_roundModel->eventFilter() == RoundTableModel::EventEdge);

    if (cacheIt != m_roundMetaCache.cend() && cacheIt->rounds && !cacheIt->rounds->isEmpty()) {
        const auto &vec = *cacheIt->rounds;
        const auto it = std::lower_bound(vec.cbegin(), vec.cend(), centerRound,
            [](const SmbRoundMeta &m, quint32 r) { return m.round < r; });
        if (it != vec.cend() && it->round == centerRound) {
            const int curIdx = int(it - vec.cbegin());
            const int fwd = (m_lastBrowseDirection >= 0) ? +1 : -1;
            const int bwd = -fwd;
            QVector<quint32> fwdList, bwdList;
            for (int i = curIdx + fwd; i >= 0 && i < vec.size() && fwdList.size() < kPrefetchRadius; i += fwd) {
                if (onlyEdge && cacheIt->allMetadataLoaded && vec.at(i).triggerEvent != FRAME_TRIGGER_EVENT_EDGE)
                    continue;
                fwdList.append(vec.at(i).round);
            }
            for (int i = curIdx + bwd; i >= 0 && i < vec.size() && bwdList.size() < (kPrefetchRadius / 2); i += bwd) {
                if (onlyEdge && cacheIt->allMetadataLoaded && vec.at(i).triggerEvent != FRAME_TRIGGER_EVENT_EDGE)
                    continue;
                bwdList.append(vec.at(i).round);
            }
            // 优先预取前进方向前 3 轮，然后交替预取后退与前进
            int fi = 0, bi = 0;
            while (fi < fwdList.size() || bi < bwdList.size()) {
                for (int k = 0; k < 2 && fi < fwdList.size(); ++k) candidates.append(fwdList.at(fi++));
                if (bi < bwdList.size()) candidates.append(bwdList.at(bi++));
            }
        }
    } else {
        const quint32 maxR = qMax(info.completedRounds, centerRound);
        for (int step = 1; step <= kPrefetchRadius; ++step) {
            const qint64 rFwd = qint64(centerRound) + qint64(m_lastBrowseDirection >= 0 ? step : -step);
            if (rFwd >= 1 && rFwd <= qint64(maxR)) candidates.append(quint32(rFwd));
            if (step <= 4) {
                const qint64 rBwd = qint64(centerRound) - qint64(m_lastBrowseDirection >= 0 ? step : -step);
                if (rBwd >= 1 && rBwd <= qint64(maxR)) candidates.append(quint32(rBwd));
            }
        }
    }

    // 过滤已缓存项
    QVector<quint32> missing;
    missing.reserve(candidates.size());
    for (quint32 r : candidates) {
        if (!m_roundPrefetchCache.contains(info.directory, r, mask))
            missing.append(r);
    }
    if (missing.isEmpty()) return;

    m_prefetchCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_prefetchCancel;
    SmbRoundPrefetchCache *cachePtr = &m_roundPrefetchCache;

    m_prefetchWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                                  [info, mask, missing, cancel, cachePtr]() {
        for (quint32 r : missing) {
            if (cancel->load(std::memory_order_relaxed)) return;
            if (cachePtr->contains(info.directory, r, mask)) continue;
            SmbReplayRecording rec = openSmbReplay(info, r, cancel.get());
            if (cancel->load(std::memory_order_relaxed) || !rec.error.isEmpty() || rec.totalPoints == 0)
                continue;
            auto sharedRec = std::make_shared<const SmbReplayRecording>(std::move(rec));
            const quint32 effMask = mask & sharedRec->info.channelMask;
            if (!effMask) continue;
            SmbReplayWindow win = readSmbReplayWindow(*sharedRec, 0, sharedRec->totalPoints, effMask,
                                                      SmbReplayDefaultTargetBuckets, cancel.get(), 4);
            if (cancel->load(std::memory_order_relaxed) || win.cancelled || win.incompleteOverview)
                continue;
            cachePtr->insert(info.directory, r, effMask, sharedRec, win);
        }
    }));
}

// ============================================================================
// 打开记录 / 缓存 0ms 快路径 / 多屏管理
// ============================================================================

void RecordReplayPanel::openRecordDirect(const SmbRecordInfo &info, quint32 round)
{
    if (!m_waveform || !m_area || m_listReader.isRunning() || m_deletePending || m_downloadPending)
        return;

    const int screenIdx = m_area->indexOf(m_waveform);
    auto &screen = m_screens[screenIdx];

    // 触发运行轮次 0ms LRU 缓存命中快路径！
    if (info.triggerRun && round > 0) {
        const quint32 wantMask = (screen.record && screen.record->info.directory == info.directory && screen.mask)
            ? (screen.mask & info.channelMask) : info.channelMask;
        std::shared_ptr<const SmbReplayRecording> cachedRec;
        SmbReplayWindow cachedWin;
        if (wantMask && m_roundPrefetchCache.lookup(info.directory, round, wantMask, cachedRec, cachedWin)) {
            if (m_loadingScreen == screenIdx && m_recordOpenCancel)
                m_recordOpenCancel->store(true, std::memory_order_relaxed);
            screen.openId = 0;
            screen.pendingRecord = {};
            screen.pendingRound = 0;
            screen.error.clear();
            screen.mask = wantMask;
            screen.record = cachedRec;
            screen.lastCacheHit = true;
            m_lastOpenedRound = round;

            // 先复位视图，再直接注入缓存波形窗口（零磁盘 IO！）
            configurePlot(screenIdx, true);
            const auto range = screen.plot ? screen.plot->fullRecordPointRange()
                                           : WaveformWidget::PointRange{0, cachedRec->totalPoints};
            const int plotW = screen.plot ? qMax(256, screen.plot->width() - 68) : 1024;
            const int displayBuckets = (plotW <= 1024) ? 1024 : SmbReplayDefaultTargetBuckets;
            const PlotRequest req{cachedRec, range.first, range.end, wantMask, displayBuckets};
            screen.wanted = req;
            screen.loaded = req;
            screen.window = cachedWin;
            screen.zoomWanted = screen.zoomLoaded = {};
            screen.zoomWindow = {};
            if (screen.plot) {
                screen.plot->setRecordWindow(screen.window);
                screen.plot->setRecordZoomWindow({});
            }

            mergeSingleRoundMeta(info.directory, cachedRec->roundMeta);
            ensureRoundMetasLoaded(info);
            syncLoadedRecordBadges();
            syncRecordSelection();
            updateActiveScreen();
            emit windowDataUpdated();
            scheduleRoundPrefetch(info, round, wantMask);
            return;
        }
    }

    if (screen.openId && screen.pendingRecord.directory == info.directory && screen.pendingRound == round)
        return;
    if (m_loadingScreen == screenIdx && m_recordOpenCancel)
        m_recordOpenCancel->store(true, std::memory_order_relaxed);
    screen.openId = ++m_nextOpenId;
    screen.pendingRecord = info;
    screen.pendingRound = round;
    screen.lastCacheHit = false;
    screen.error.clear();
    updateActiveScreen();
    loadRecording();
}

void RecordReplayPanel::openSelectedRecord()
{
    const auto *info = currentSelectedRecord();
    if (!info || !m_waveform || m_listReader.isRunning() || m_deletePending || m_downloadPending ||
        m_listRoot != m_root->text().trimmed())
        return;

    quint32 round = 0;
    if (info->triggerRun) {
        // 若当前虚拟轮次表选中了有效轮次，直接打开该轮；否则打开第 1 轮
        if (m_contextRecordDir == info->directory && m_roundTable && m_roundModel &&
            m_roundTable->currentIndex().isValid()) {
            round = m_roundModel->roundAtRow(m_roundTable->currentIndex().row());
        }
        if (round == 0) {
            if (info->completedRounds == 0u) return;
            round = 1u;
        }
    }
    openRecordDirect(*info, round);
}

void RecordReplayPanel::loadRecording()
{
    if (m_loadingOpenId || !m_replayMode) return;
    for (auto it = m_screens.cbegin(); it != m_screens.cend(); ++it) {
        if (!it->openId) continue;
        const auto info = it->pendingRecord;
        const auto round = it->pendingRound;
        m_loadingScreen = it.key();
        m_loadingOpenId = it->openId;
        m_recordOpenCancel = std::make_shared<std::atomic_bool>(false);
        const auto cancel = m_recordOpenCancel;
        m_recordReader.setFuture(QtConcurrent::run(ScopeThreadPools::replayIoPool(),
                                                   [info, round, cancel]() {
            return openSmbReplay(info, round, cancel.get());
        }));
        return;
    }
}

void RecordReplayPanel::showRecording()
{
    const quint64 id = m_loadingOpenId;
    m_loadingOpenId = 0;
    m_recordOpenCancel.reset();
    auto it = m_screens.find(m_loadingScreen);
    if (it == m_screens.end() || it->openId != id) {
        loadRecording();
        return;
    }
    const int index = it.key();
    it->openId = 0;
    it->pendingRecord = {};
    auto recording = m_recordReader.result();
    if (recording.error.isEmpty()) {
        const auto &info = recording.info;
        if (!it->record || it->record->info.directory != info.directory)
            it->mask = info.channelMask;
        else
            it->mask &= info.channelMask;
        it->record = std::make_shared<const SmbReplayRecording>(std::move(recording));
        it->lastCacheHit = false;
        m_lastOpenedRound = it->record->round;
        if (it->record->info.triggerRun) {
            mergeSingleRoundMeta(it->record->info.directory, it->record->roundMeta);
            ensureRoundMetasLoaded(it->record->info);
        }
        configurePlot(index, true);
    } else {
        it->error = QStringLiteral("记录 #%1：%2").arg(recording.info.recordId).arg(recording.error);
    }
    syncLoadedRecordBadges();
    if (m_area && m_area->indexOf(m_waveform) == index) {
        updateActiveScreen();
        syncRecordSelection();
    } else {
        updateWindowRequest();
    }
    loadRecording();
}

void RecordReplayPanel::syncLoadedRecordBadges()
{
    if (!m_recordModel) return;
    QHash<QString, int> map;
    for (auto it = m_screens.cbegin(); it != m_screens.cend(); ++it) {
        if (it->record && !it->record->info.directory.isEmpty())
            map.insert(it->record->info.directory, it.key() + 1);
    }
    m_recordModel->setLoadedScreens(map);
}

void RecordReplayPanel::syncRecordSelection()
{
    const auto *record = m_waveform ? m_waveform->replayRecord() : nullptr;
    if (!record || !m_recordModel || !m_recordView) return;

    const QModelIndex recIdx = m_recordModel->indexForRecordDirectory(record->info.directory);
    if (recIdx.isValid() && m_recordView->currentIndex() != recIdx) {
        const QSignalBlocker blk(m_recordView->selectionModel());
        m_recordView->setCurrentIndex(recIdx);
        m_recordView->selectionModel()->select(recIdx, QItemSelectionModel::ClearAndSelect);
        m_recordView->scrollTo(recIdx, QAbstractItemView::EnsureVisible);
    }

    showContextPaneForRecord(&record->info);

    if (record->info.triggerRun && record->round > 0 && m_roundModel && m_roundTable) {
        m_roundModel->setActiveRound(record->round);
        const int row = m_roundModel->rowForRound(record->round);
        if (row >= 0) {
            const QModelIndex rIdx = m_roundModel->index(row, 0);
            if (m_roundTable->currentIndex().row() != row) {
                const QSignalBlocker blk(m_roundTable->selectionModel());
                m_roundTable->setCurrentIndex(rIdx);
                m_roundTable->scrollTo(rIdx, QAbstractItemView::EnsureVisible);
            }
        }
    }
}

void RecordReplayPanel::updateActiveScreen()
{
    const int index = (m_area && m_waveform) ? m_area->indexOf(m_waveform) : 0;
    const auto screen = m_screens.constFind(index);
    const auto *record = m_waveform ? m_waveform->replayRecord() : nullptr;

    if (record) {
        const auto &info = record->info;
        const QString state = record->complete ? QStringLiteral("已结束，段号和点号连续") : record->warning;
        QString capture = record->round ? QStringLiteral("第 %1 次触发").arg(record->round) : recordType(info);
        if (record->triggerEvent == FRAME_TRIGGER_EVENT_AUTO || record->triggerEvent == FRAME_TRIGGER_EVENT_FORCED)
            capture += QStringLiteral(" · ") + triggerEventText(record->triggerEvent);
        QString summary = state;
        if (!info.timeSource.isEmpty() || record->hasAbsoluteTime())
            summary += QStringLiteral(" · ") + formatTimeSourceLabel(info.timeSource, info.syncUncertaintyNs);
        m_recordStatus->setText(QStringLiteral("测试 %1 · %2 · %3 秒\n%4").arg(info.recordId)
            .arg(capture).arg(double(record->totalPoints) / info.sampleRate, 0, 'g', 10).arg(summary));
    } else if (screen != m_screens.cend() && screen->openId) {
        m_recordStatus->setText(QStringLiteral("正在读取测试 %1%2…")
            .arg(screen->pendingRecord.recordId)
            .arg(screen->pendingRound ? QStringLiteral(" · 第 %1 次触发").arg(screen->pendingRound) : QString()));
    } else if (screen != m_screens.cend() && !screen->error.isEmpty()) {
        m_recordStatus->setText(screen->error);
    } else {
        m_recordStatus->setText(QStringLiteral("选择记录后在当前屏打开"));
    }

    if (m_absTimeBtn) m_absTimeBtn->setEnabled(record && record->hasAbsoluteTime());
    setAbsoluteTimeMode(isAbsoluteTimeMode() && m_absTimeBtn && m_absTimeBtn->isEnabled());

    updateScreenHeaderBar();
    updateRecordActions();
    updateWindowRequest();
    emit activePlotConfigured();
    emit measurementChanged();
}

void RecordReplayPanel::configurePlot(int index, bool resetView)
{
    auto &screen = m_screens[index];
    if (resetView) {
        screen.resetView = true;
        screen.wanted = screen.loaded = {};
        screen.window = {};
        screen.zoomWanted = screen.zoomLoaded = {};
        screen.zoomWindow = {};
    }
    auto *plot = m_area ? m_area->widgetAt(index) : nullptr;
    if (!plot) return;
    const bool newPlot = plot != screen.plot;
    if (!newPlot && !screen.resetView) return;
    screen.plot = plot;
    resetView = screen.resetView;
    screen.resetView = false;
    {
        const QSignalBlocker block(plot);
        plot->setReplayRecord(screen.record, true);
        plot->setChannelMask(screen.mask);
        if (screen.record) {
            const double duration = screen.record->totalPoints * 1000.0 / screen.record->info.sampleRate;
            const double scale = resetView ? qMin(10.0, duration / 10.0) : plot->timeScaleMs();
            const double offset = resetView ? qMax(0.0, duration - scale * 10.0) : m_area->savedTimeOffset(index);
            plot->setView(scale, plot->verticalScale(), offset, plot->verticalOffsetV());
            plot->setRecordWindow(screen.window);
            plot->setRecordZoomWindow(screen.zoomWindow, screen.zoomLoaded.first, screen.zoomLoaded.end);
        }
    }
    if (newPlot) {
        connect(plot, &WaveformWidget::viewChanged, this, &RecordReplayPanel::updateWindowRequest,
                Qt::UniqueConnection);
        connect(plot, &WaveformWidget::zoomStateChanged, this, &RecordReplayPanel::updateWindowRequest,
                Qt::UniqueConnection);
        connect(plot, &WaveformWidget::cursorXChanged, this, &RecordReplayPanel::onPlotCursorChanged,
                Qt::UniqueConnection);
        connect(plot, &WaveformWidget::cursorModeChanged, this, &RecordReplayPanel::onPlotCursorChanged,
                Qt::UniqueConnection);
        connect(plot, &WaveformWidget::cursorStateChanged, this, &RecordReplayPanel::onPlotCursorChanged,
                Qt::UniqueConnection);
        // 波形底部通道芯片单击切换显示通道：直接驱动回放掩码刷新！
        connect(plot, &WaveformWidget::channelMaskChanged, this, [this, plot](quint32 mask) {
            if (!m_replayMode || !m_area) return;
            const int scrIdx = m_area->indexOf(plot);
            if (scrIdx < 0 || !m_screens.contains(scrIdx)) return;
            auto &scr = m_screens[scrIdx];
            if (!scr.record) return;
            const quint32 clamped = mask & scr.record->info.channelMask;
            if (scr.mask == clamped) return;
            scr.mask = clamped;
            if (!clamped) {
                plot->setRecordWindow({});
                plot->setRecordZoomWindow({});
            }
            updateWindowRequest();
            emit activePlotConfigured();
        }, Qt::UniqueConnection);
        plot->setTriggerLevelEditable(false);
    }
    plot->refreshCursorReadouts();
    if (m_area && index == m_area->indexOf(m_waveform))
        emit activePlotConfigured();
}

void RecordReplayPanel::onPlotCursorChanged()
{
    if (sender() == m_waveform && m_measureRange == int(WaveformWidget::MeasureRange::Cursors))
        updateWindowRequest();
}

// ============================================================================
// 导出（Bin / CSV / TDMS）与时区 / 定位 / 时间轴同步
// ============================================================================

void RecordReplayPanel::exportSelectedCapture()
{
    if (m_exportReader.isRunning() || !m_area || !m_waveform) return;
    const auto record = m_screens.value(m_area->indexOf(m_waveform)).record;
    if (record && !record->info.finite) {
        exportSelection();
        return;
    }
    if (!record || !record->info.finite || !record->complete) {
        emit exportStatus(QStringLiteral("请选择已完整保存的单次记录或触发轮次"));
        return;
    }
    const QString name = record->round
        ? QStringLiteral("test_%1_round_%2.bin").arg(record->info.recordId).arg(record->round)
        : QStringLiteral("test_%1.bin").arg(record->info.recordId);
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出当前采集"),
        name, QStringLiteral("波形二进制文件 (*.bin)"));
    if (path.isEmpty()) return;
    m_exportPath = path;
    m_exportReader.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                               [record, path]() { return exportSmbCapture(*record, path); }));
    updateRecordActions();
    emit exportStatus(QStringLiteral("正在导出测试 #%1 的波形").arg(record->info.recordId));
}

void RecordReplayPanel::exportSelection()
{
    if (!m_area || !m_waveform || m_exportReader.isRunning()) return;
    const auto record = m_screens.value(m_area->indexOf(m_waveform)).record;
    if (!record) return;
    const quint32 mask = m_waveform->channelMask() & record->info.channelMask;
    const bool useCursors = (m_measureRange == int(WaveformWidget::MeasureRange::Cursors) || m_measureRange == 5);
    const auto range = useCursors
        ? m_waveform->recordPointRangeBetweenCursors(m_measureCursorStart, m_measureCursorEnd)
        : m_waveform->recordPointRange(WaveformWidget::MeasureRange::View);
    if (!mask || range.end <= range.first || range.end - range.first > WD_RING_SAMPLES) {
        emit exportStatus(QStringLiteral("请选择显示通道，并将视窗或光标区间缩至每路 1,048,576 点以内"));
        return;
    }
    const QString name = QStringLiteral("test_%1_%2_%3.bin")
        .arg(record->info.recordId).arg(range.first).arg(range.end);
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出活动屏区间"),
        name, QStringLiteral("波形二进制文件 (*.bin)"));
    if (path.isEmpty()) return;
    m_exportPath = path;
    m_exportReader.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                               [record, path, range, mask]() {
        return exportSmbRange(*record, path, range.first, range.end, mask);
    }));
    updateRecordActions();
    emit exportStatus(QStringLiteral("正在导出测试 #%1 的活动屏区间").arg(record->info.recordId));
}

void RecordReplayPanel::exportSelectionTdms()
{
    if (!m_area || !m_waveform || m_exportReader.isRunning()) return;
    const auto record = m_screens.value(m_area->indexOf(m_waveform)).record;
    if (!record) return;
    const quint32 mask = m_waveform->channelMask() & record->info.channelMask;
    if (!mask) { emit exportStatus(QStringLiteral("请选择导出通道")); return; }
    const auto choice = QMessageBox::question(this, QStringLiteral("TDMS 导出范围"),
        QStringLiteral("导出整条记录？选择否将导出当前视窗或光标区间。"),
        QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel);
    if (choice == QMessageBox::Cancel) return;
    const bool useCursors = (m_measureRange == int(WaveformWidget::MeasureRange::Cursors) || m_measureRange == 5);
    auto range = useCursors
        ? m_waveform->recordPointRangeBetweenCursors(m_measureCursorStart, m_measureCursorEnd)
        : m_waveform->recordPointRange(WaveformWidget::MeasureRange::View);
    if (choice == QMessageBox::Yes) range = {0, record->totalPoints};
    if (range.end <= range.first) {
        emit exportStatus(QStringLiteral("当前选择区间无有效样点"));
        return;
    }
    const QString defaultTdmsName = record->round
        ? QStringLiteral("record_%1_round_%2.tdms").arg(record->info.recordId).arg(record->round)
        : QStringLiteral("record_%1.tdms").arg(record->info.recordId);
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出 NI TDMS 波形"), defaultTdmsName, QStringLiteral("NI TDMS 波形 (*.tdms)"));
    if (path.isEmpty()) return;
    m_exportPath = path;
    m_exportCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_exportCancel;
    if (m_exportProgressDialog) {
        m_exportProgressDialog->hide();
        m_exportProgressDialog->deleteLater();
        m_exportProgressDialog.clear();
    }
    auto *dlg = new QProgressDialog(
        QStringLiteral("正在流式导出 NI TDMS（测试 #%1）…").arg(record->info.recordId),
        QStringLiteral("取消"), 0, 100, this);
    dlg->setWindowTitle(QStringLiteral("导出 NI TDMS"));
    dlg->setWindowModality(Qt::NonModal);
    dlg->setMinimumDuration(200);
    dlg->setAutoClose(false);
    dlg->setAutoReset(false);
    connect(dlg, &QProgressDialog::canceled, this, [cancel]() {
        if (cancel) cancel->store(true, std::memory_order_relaxed);
    });
    m_exportProgressDialog = dlg;
    QPointer<QProgressDialog> dlgPtr(dlg);
    const quint64 recId = record->info.recordId;
    auto progressCb = [this, dlgPtr, recId](int pct, quint64 donePts, quint64 totalPts) {
        QMetaObject::invokeMethod(this, [dlgPtr, recId, pct, donePts, totalPts]() {
            if (!dlgPtr) return;
            dlgPtr->setValue(qBound(0, pct, 100));
            dlgPtr->setLabelText(QStringLiteral("正在流式导出 NI TDMS（测试 #%1）：%2 / %3 点 (%4%)")
                                     .arg(recId).arg(donePts).arg(totalPts).arg(qBound(0, pct, 100)));
        }, Qt::QueuedConnection);
    };
    m_exportReader.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                               [record, path, range, mask, cancel, progressCb] {
        return exportSmbRangeTdms(*record, path, range.first, range.end, mask, cancel.get(), progressCb);
    }));
    updateRecordActions();
    emit exportStatus(QStringLiteral("正在导出测试 #%1 的 TDMS 波形").arg(record->info.recordId));
}

void RecordReplayPanel::exportSelectionCsv()
{
    if (!m_area || !m_waveform || m_exportReader.isRunning()) return;
    const auto record = m_screens.value(m_area->indexOf(m_waveform)).record;
    if (!record) return;
    const quint32 mask = m_waveform->channelMask() & record->info.channelMask;
    const bool useCursors = (m_measureRange == int(WaveformWidget::MeasureRange::Cursors) || m_measureRange == 5);
    const auto range = useCursors
        ? m_waveform->recordPointRangeBetweenCursors(m_measureCursorStart, m_measureCursorEnd)
        : m_waveform->recordPointRange(WaveformWidget::MeasureRange::View);
    if (!mask || range.end <= range.first || range.end - range.first > WD_RING_SAMPLES) {
        emit exportStatus(QStringLiteral("请选择显示通道，并将视窗或光标区间缩至每路 1,048,576 点以内"));
        return;
    }
    const QString name = QStringLiteral("test_%1_%2_%3.csv")
        .arg(record->info.recordId).arg(range.first).arg(range.end);
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出活动屏 CSV"),
        name, QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;
    m_exportPath = path;
    m_exportReader.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                                               [record, path, range, mask]() {
        return exportSmbRangeCsv(*record, path, range.first, range.end, mask, record->hasAbsoluteTime());
    }));
    updateRecordActions();
    emit exportStatus(QStringLiteral("正在导出测试 #%1 的 CSV 表格").arg(record->info.recordId));
}

bool RecordReplayPanel::isAbsoluteTimeMode() const
{
    return m_absTimeBtn && m_absTimeBtn->isChecked();
}

void RecordReplayPanel::setAbsoluteTimeMode(bool enabled)
{
    const auto *record = m_waveform ? m_waveform->replayRecord() : nullptr;
    enabled = enabled && record && record->hasAbsoluteTime();
    if (m_absTimeBtn) m_absTimeBtn->setChecked(enabled);
    if (m_relTimeBtn) m_relTimeBtn->setChecked(!enabled);
    if (m_area) for (auto *plot : m_area->widgets()) plot->setAbsoluteTimeMode(enabled);
    emit absoluteTimeModeChanged(enabled, enabled ? record->baseUtcEpochNsForT0() : -1);
    syncTimelineBar();
}

void RecordReplayPanel::refreshDisplayTimeZone()
{
    if (m_absTimeBtn)
        m_absTimeBtn->setText(QStringLiteral("绝对时标 (%1)").arg(displayTimeZoneShortLabel()));
    if (m_recordModel) m_recordModel->refreshDisplayTimeZone();
    if (m_roundModel) m_roundModel->refreshDisplayTimeZone();
    if (m_lastStorageInfo.valid) updateStorageLabel(m_lastStorageInfo);
    updateScreenHeaderBar();
    if (m_replayMode) syncTimelineBar();
}

std::shared_ptr<const SmbReplayRecording> RecordReplayPanel::activeReplayRecord() const
{
    if (!m_area || !m_waveform) return {};
    const int idx = m_area->indexOf(m_waveform);
    const auto it = m_screens.constFind(idx);
    return (it != m_screens.cend()) ? it->record : std::shared_ptr<const SmbReplayRecording>{};
}

bool RecordReplayPanel::jumpToRecordPoint(int ch, quint64 sampleIndex, double windowMs)
{
    if (!m_area || !m_waveform) return false;
    const int index = m_area->indexOf(m_waveform);
    auto it = m_screens.find(index);
    if (it == m_screens.end() || !it->record || it->record->info.sampleRate == 0 || it->record->totalPoints == 0)
        return false;

    const auto &rec = *it->record;
    const double rate = double(rec.info.sampleRate);
    const double durationMs = double(rec.totalPoints) * 1000.0 / rate;
    const quint64 clampedIdx = qMin(sampleIndex, rec.totalPoints > 0 ? rec.totalPoints - 1 : 0ULL);
    const double targetFromStartMs = double(clampedIdx) * 1000.0 / rate;

    if (ch >= 0 && ch < int(WD6522_CHANNEL_COUNT)) {
        const quint32 bit = 1u << ch;
        if ((rec.info.channelMask & bit) && !(m_waveform->channelMask() & bit)) {
            it->mask |= bit;
            m_waveform->setChannelMask(it->mask);
        }
        if (rec.info.channelMask & bit)
            m_waveform->setFocusChannel(ch);
    }

    const double maxScaleMs = qMax(0.00001, durationMs / 10.0);
    const double wantScaleMs = qBound(0.00001, (windowMs > 0.0 ? windowMs : 0.05) / 10.0, maxScaleMs);
    const double fullSpanMs = wantScaleMs * 10.0;
    const double maxOffsetMs = qMax(0.0, durationMs - fullSpanMs);
    const double targetOffsetMs = qBound(0.0, durationMs - targetFromStartMs - 0.5 * fullSpanMs, maxOffsetMs);

    if (m_waveform->zoomEnabled())
        m_waveform->setZoomEnabled(false);
    m_waveform->setView(wantScaleMs, m_waveform->verticalScale(), targetOffsetMs, m_waveform->verticalOffsetV());
    updateWindowRequest();
    emit activePlotConfigured();
    return true;
}

void RecordReplayPanel::syncTimelineBar()
{
    if (!m_timelineBar) return;
    if (!m_replayMode || !m_waveform || !m_area) {
        m_timelineBar->clear();
        return;
    }
    const auto *record = m_waveform->replayRecord();
    if (!record || record->info.sampleRate == 0 || record->totalPoints == 0) {
        m_timelineBar->clear();
        return;
    }

    const auto &info = record->info;
    const double durationMs = double(record->totalPoints) * 1000.0 / double(info.sampleRate);
    const double winMs = m_waveform->timeScaleMs() * 10.0;
    const double viewEndFromStartMs = durationMs - m_waveform->timeOffsetMs();
    const double viewStartFromStartMs = qBound(0.0, viewEndFromStartMs - winMs, qMax(0.0, durationMs - winMs));

    ReplayTimelineBar::TimelineState ts;
    ts.active = true;
    ts.durationMs = durationMs;
    ts.windowMs = winMs;
    ts.viewStartFromStartMs = viewStartFromStartMs;
    ts.hasTrigger = info.finite;
    ts.triggerFromStartMs = info.finite ? (double(info.triggerPoint) * 1000.0 / double(info.sampleRate)) : 0.0;
    ts.absoluteTime = isAbsoluteTimeMode() && record->hasAbsoluteTime();
    ts.baseUtcEpochNs = ts.absoluteTime ? record->baseUtcEpochNsForT0() : -1;

    ReplayTimelineBar::RoundNavState rs;
    if (info.triggerRun && record->round > 0) {
        const int idx = m_area->indexOf(m_waveform);
        rs.active = true;
        rs.recordId = info.recordId;
        rs.recordInfo = info;
        rs.currentRound = record->round;
        rs.currentRoundMeta = record->roundMeta;
        rs.cacheHit = m_screens.value(idx).lastCacheHit;
        const auto cacheIt = m_roundMetaCache.constFind(info.directory);
        if (cacheIt != m_roundMetaCache.cend() && cacheIt->rounds) {
            rs.rounds = cacheIt->rounds;
            rs.roundsVersion = cacheIt->version;
            rs.allMetadataLoaded = cacheIt->allMetadataLoaded;
        }
        rs.fallbackTotalRounds = qMax<int>(int(info.completedRounds), record->rounds.size());
        rs.loading = m_roundMetaLoading.contains(info.directory);
    }

    m_timelineBar->setRoundNavState(rs);
    m_timelineBar->setTimelineState(ts);
}

void RecordReplayPanel::setFftSamplePoints(int points)
{
    if (m_fftSamplePoints == points) return;
    m_fftSamplePoints = points;
    updateWindowRequest();
}

void RecordReplayPanel::updateWindowRequest()
{
    if (!m_replayMode || !m_area) return;
    bool windowChanged = false;
    bool needWindowLoad = false;
    for (int i = 0; i < m_area->count(); ++i) {
        auto &screen = m_screens[i];
        if (!screen.plot || !screen.record) continue;
        const auto range = screen.plot->fullRecordPointRange();
        const int plotW = qMax(256, screen.plot->width() - 68);
        const int baseBuckets = (plotW <= 1024) ? 1024 : SmbReplayDefaultTargetBuckets;
        const bool zoomed = screen.plot->zoomEnabled();
        const bool fftNeedsRawMain = screen.plot == m_waveform && !zoomed && m_fftSamplePoints > 0 &&
            range.end - range.first <= 2 * quint64(m_fftSamplePoints);
        const int targetBuckets = fftNeedsRawMain ? 0 : baseBuckets;
        const PlotRequest request{screen.record, range.first, range.end, screen.mask, targetBuckets};
        if (request == screen.wanted) {
            if (request != screen.loaded) needWindowLoad = true;
        } else {
            screen.wanted = request;
            windowChanged = true;
            needWindowLoad = true;
            if (m_windowScreen == i && !m_loadingIsZoom && m_windowCancel)
                m_windowCancel->store(true, std::memory_order_relaxed);
        }

        // 独立高清 M Zoom 下窗数据请求：上窗保全局概览，下窗按 Zoom 区间独立读满采样率/高分辨率数据
        if (zoomed) {
            const auto zRange = screen.plot->zoomRecordPointRange();
            const bool fftNeedsRawZoom = screen.plot == m_waveform && m_fftSamplePoints > 0 &&
                zRange.end - zRange.first <= 2 * quint64(m_fftSamplePoints);
            const int zoomTargetBuckets = fftNeedsRawZoom ? 0 : baseBuckets;
            const PlotRequest zReq{screen.record, zRange.first, zRange.end, screen.mask, zoomTargetBuckets};
            if (zReq == screen.zoomWanted) {
                if (zReq != screen.zoomLoaded) needWindowLoad = true;
            } else {
                screen.zoomWanted = zReq;
                windowChanged = true;
                needWindowLoad = true;
                if (m_windowScreen == i && m_loadingIsZoom && m_windowCancel)
                    m_windowCancel->store(true, std::memory_order_relaxed);
            }
        } else if (screen.zoomWanted != PlotRequest{} || screen.zoomLoaded != PlotRequest{} ||
                   !screen.zoomWindow.spans.isEmpty()) {
            if (m_windowScreen == i && m_loadingIsZoom && m_windowCancel)
                m_windowCancel->store(true, std::memory_order_relaxed);
            screen.zoomWanted = screen.zoomLoaded = {};
            screen.zoomWindow = {};
            screen.plot->setRecordZoomWindow({});
        }
    }

    const auto active = m_screens.constFind(m_area->indexOf(m_waveform));
    PlotRequest measurement;
    if (active != m_screens.cend() && active->record) {
        if (m_measureRange >= 0 && m_measureRange <= int(WaveformWidget::MeasureRange::Whole)) {
            const auto mode = static_cast<WaveformWidget::MeasureRange>(m_measureRange);
            auto range = (mode == WaveformWidget::MeasureRange::Cursors)
                ? m_waveform->recordPointRangeBetweenCursors(m_measureCursorStart, m_measureCursorEnd)
                : m_waveform->recordPointRange(mode);
            if (mode == WaveformWidget::MeasureRange::Recent) {
                const auto &view = active->wanted;
                range = {view.end - qMin<quint64>(10000, view.end - view.first), view.end};
            }
            measurement = {active->record, range.first, range.end, active->mask};
        }
    }
    syncTimelineBar();
    bool measureChanged = false;
    if (!(measurement == m_measureRequest)) {
        const bool sourceOrMaskChanged = (m_measureRequest.record != measurement.record) ||
                                         (m_measureRequest.mask != measurement.mask) ||
                                         !measurement.record || measurement.end <= measurement.first;
        m_measureRequest = measurement;
        m_loadedMeasurement = {};
        if (m_measureCancel) m_measureCancel->store(true, std::memory_order_relaxed);
        measureChanged = true;
        if (sourceOrMaskChanged) {
            m_measurements.clear();
            emit measurementChanged();
        }
    }
    updateWindowStatus();
    if (windowChanged) {
        m_measureTimer.stop();
        m_windowTimer.start();
    } else if (measureChanged && !needWindowLoad && m_windowScreen < 0) {
        m_measureTimer.start();
    }
}

void RecordReplayPanel::loadWindow()
{
    if (!m_replayMode || m_windowScreen >= 0 || !m_area) return;
    for (int i = 0; i < m_area->count(); ++i) {
        auto &screen = m_screens[i];
        // 优先加载 M Zoom 高清下窗（通常仅数 KB~百 KB，毫秒级出图），再补齐上窗全景概览
        const auto zRequest = screen.zoomWanted;
        if (zRequest.record && zRequest != screen.zoomLoaded) {
            if (!zRequest.mask || zRequest.end <= zRequest.first) {
                screen.zoomLoaded = zRequest;
                screen.zoomWindow = {};
                if (screen.plot) screen.plot->setRecordZoomWindow({});
            } else {
                m_windowScreen = i;
                m_loadingIsZoom = true;
                m_loadingWindow = zRequest;
                m_windowCancel = std::make_shared<std::atomic_bool>(false);
                const auto cancel = m_windowCancel;
                m_windowReader.setFuture(QtConcurrent::run(ScopeThreadPools::replayIoPool(),
                                                           [zRequest, cancel]() {
                    return readSmbReplayWindow(*zRequest.record, zRequest.first, zRequest.end, zRequest.mask,
                                               zRequest.targetBuckets, cancel.get(), 4);
                }));
                return;
            }
        }
        const auto request = screen.wanted;
        if (request.record && request != screen.loaded) {
            if (!request.mask || request.end <= request.first) {
                screen.loaded = request;
                screen.window = {};
                if (screen.plot) screen.plot->setRecordWindow({});
            } else {
                m_windowScreen = i;
                m_loadingIsZoom = false;
                m_loadingWindow = request;
                m_windowCancel = std::make_shared<std::atomic_bool>(false);
                const auto cancel = m_windowCancel;
                m_windowReader.setFuture(QtConcurrent::run(ScopeThreadPools::replayIoPool(),
                                                           [request, cancel]() {
                    return readSmbReplayWindow(*request.record, request.first, request.end, request.mask,
                                               request.targetBuckets, cancel.get(), 4);
                }));
                return;
            }
        }
    }
    updateWindowStatus();
    if (m_measureRequest.record && !(m_measureRequest == m_loadedMeasurement) &&
        !m_measureCancel && !m_measureTimer.isActive()) {
        m_measureTimer.start();
    }
}

void RecordReplayPanel::updateWindowStatus()
{
    if (!m_windowStatus || m_windowStatus->isHidden()) return;
    const auto active = (m_area && m_waveform) ? m_screens.constFind(m_area->indexOf(m_waveform)) : m_screens.cend();
    QString nextText;
    if (active != m_screens.cend() && active->record) {
        const auto &view = active->wanted;
        if (!view.mask) {
            nextText = QStringLiteral("请选择显示通道");
        } else if (active->window.incompleteOverview && !active->window.spans.isEmpty()) {
            nextText = QStringLiteral("点号 [%1, %2)  正在生成全景索引（%3/%4 段）…")
                .arg(view.first).arg(view.end)
                .arg(active->window.cachedSegments).arg(active->window.totalSegments);
        } else if (!(view == active->loaded)) {
            nextText = QStringLiteral("正在读取点号 [%1, %2)…").arg(view.first).arg(view.end);
        } else {
            const auto &window = active->window;
            QString status = window.warning;
            if (status.isEmpty() && window.spans.isEmpty())
                status = QStringLiteral("当前时间范围没有已保存的波形");
            status += windowMeasurements(window, active->record->info, view.mask);
            nextText = QStringLiteral("点号 [%1, %2)  %3").arg(view.first).arg(view.end).arg(status);
        }
    }
    if (m_windowStatus && m_windowStatus->text() != nextText)
        m_windowStatus->setText(nextText);
}

void RecordReplayPanel::loadMeasurements()
{
    if (!m_replayMode || m_windowScreen >= 0 || m_windowTimer.isActive()) return;
    const auto range = m_measureRequest;
    if (m_measureCancel || !range.record || !range.mask || range.end <= range.first ||
        range == m_loadedMeasurement) return;
    m_loadingMeasurement = range;
    m_measureCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_measureCancel;
    m_measureReader.setFuture(QtConcurrent::run(ScopeThreadPools::replayIoPool(),
                                                [range, cancel]() {
        return measureSmbRange(*range.record, range.first, range.end, range.mask, cancel.get());
    }));
}
