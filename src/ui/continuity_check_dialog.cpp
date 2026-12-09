#include "continuity_check_dialog.h"

#include "frame_def.h"
#include "scope_thread_pools.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QTableWidget>
#include <QTextStream>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>

namespace {

QString formatPointCountShort(quint64 pts)
{
    if (pts >= 1000000000ULL) return QStringLiteral("%1G 点").arg(double(pts) / 1e9, 0, 'f', 2);
    if (pts >= 1000000ULL)    return QStringLiteral("%1M 点").arg(double(pts) / 1e6, 0, 'f', 2);
    if (pts >= 1000ULL)       return QStringLiteral("%1K 点").arg(double(pts) / 1e3, 0, 'f', 1);
    return QStringLiteral("%1 点").arg(pts);
}

QString csvEscape(const QString &s)
{
    if (s.contains(QLatin1Char(',')) || s.contains(QLatin1Char('"')) || s.contains(QLatin1Char('\n'))) {
        QString out = s;
        out.replace(QLatin1Char('"'), QStringLiteral("\"\""));
        return QLatin1Char('"') + out + QLatin1Char('"');
    }
    return s;
}

} // namespace

ContinuityCheckDialog::ContinuityCheckDialog(QWidget *parent)
    : QDialog(parent)
{
    setObjectName(QStringLiteral("continuityCheckDialog"));
    setWindowTitle(QStringLiteral("波形连续性检测"));
    resize(920, 620);
    setMinimumSize(760, 480);

    setupUi();

    connect(&m_watcher, &QFutureWatcher<ContinuityReport>::finished,
            this, &ContinuityCheckDialog::onWorkerFinished);
}

ContinuityCheckDialog::~ContinuityCheckDialog()
{
    cancelCheck();
    if (m_watcher.isRunning())
        m_watcher.waitForFinished();
}

void ContinuityCheckDialog::setupUi()
{
    setStyleSheet(QStringLiteral(
        "QDialog#continuityCheckDialog { background:#0B121C; color:#DCE7F3; }"
        "QDialog#continuityCheckDialog QLabel { color:#C8D8E8; background:transparent; }"
        "QDialog#continuityCheckDialog QComboBox, QDialog#continuityCheckDialog QDoubleSpinBox {"
        "  background:#111B29; color:#EAF4FC; border:1px solid #30455E; border-radius:2px; padding:3px 6px; }"
        "QDialog#continuityCheckDialog QComboBox:focus, QDialog#continuityCheckDialog QDoubleSpinBox:focus {"
        "  border-color:#39A5C8; }"
        "QDialog#continuityCheckDialog QCheckBox { color:#C8D8E8; spacing:5px; }"
        "QDialog#continuityCheckDialog QPushButton {"
        "  background:#182436; color:#D4E3F1; border:1px solid #354A63; border-radius:2px; padding:4px 12px; }"
        "QDialog#continuityCheckDialog QPushButton:hover:enabled { border-color:#39A5C8; color:#FFFFFF; background:#1F3147; }"
        "QDialog#continuityCheckDialog QPushButton:disabled { color:#5A6C80; border-color:#222F40; background:#101722; }"
        "QDialog#continuityCheckDialog QPushButton#continuityStartBtn {"
        "  background:#1A4B66; border-color:#39A5C8; color:#F0FAFF; font-weight:bold; }"
        "QDialog#continuityCheckDialog QPushButton#continuityStartBtn:hover:enabled {"
        "  background:#226183; border-color:#63CCF0; }"
        "QDialog#continuityCheckDialog QProgressBar {"
        "  background:#0E1622; border:1px solid #2C4057; border-radius:2px; text-align:center; color:#EAF6FC; font-size:11px; }"
        "QDialog#continuityCheckDialog QProgressBar::chunk { background:#27799E; }"
        "QDialog#continuityCheckDialog QTableWidget {"
        "  background:#0C1420; color:#DCE7F3; alternate-background-color:#101A29;"
        "  border:1px solid #2A3D54; gridline-color:#1B2B3F; selection-background-color:#1D4F6E; selection-color:#FFFFFF; }"
        "QDialog#continuityCheckDialog QHeaderView::section {"
        "  background:#142132; color:#9BB4CC; border:0; border-right:1px solid #24374D;"
        "  border-bottom:1px solid #24374D; padding:4px 6px; font-size:11px; font-weight:bold; }"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    // 顶部数据源横幅
    m_sourceLbl = new QLabel(QStringLiteral("数据源：未选择"), this);
    m_sourceLbl->setObjectName(QStringLiteral("continuitySourceLabel"));
    m_sourceLbl->setStyleSheet(QStringLiteral(
        "background:#111C2B; border:1px solid #273B52; border-left:3px solid #39A5C8;"
        " border-radius:2px; padding:6px 10px; color:#EAF6FC; font-weight:bold;"));
    root->addWidget(m_sourceLbl);

    // 参数配置与操作栏
    auto *ctrlFrame = new QFrame(this);
    ctrlFrame->setStyleSheet(QStringLiteral(
        "QFrame { background:#101926; border:1px solid #24364B; border-radius:2px; }"));
    auto *ctrlGrid = new QGridLayout(ctrlFrame);
    ctrlGrid->setContentsMargins(8, 7, 8, 7);
    ctrlGrid->setHorizontalSpacing(8);
    ctrlGrid->setVerticalSpacing(6);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("检测范围:"), ctrlFrame), 0, 0);
    m_scopeCombo = new QComboBox(ctrlFrame);
    m_scopeCombo->setObjectName(QStringLiteral("continuityScopeCombo"));
    m_scopeCombo->setMinimumWidth(220);
    ctrlGrid->addWidget(m_scopeCombo, 0, 1, 1, 2);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("通道:"), ctrlFrame), 0, 3);
    m_channelCombo = new QComboBox(ctrlFrame);
    m_channelCombo->setObjectName(QStringLiteral("continuityChannelCombo"));
    m_channelCombo->setMinimumWidth(130);
    ctrlGrid->addWidget(m_channelCombo, 0, 4);

    m_startBtn = new QPushButton(QStringLiteral("开始检测"), ctrlFrame);
    m_startBtn->setObjectName(QStringLiteral("continuityStartBtn"));
    m_startBtn->setMinimumHeight(26);
    connect(m_startBtn, &QPushButton::clicked, this, &ContinuityCheckDialog::onStartClicked);
    ctrlGrid->addWidget(m_startBtn, 0, 5);

    m_cancelBtn = new QPushButton(QStringLiteral("取消"), ctrlFrame);
    m_cancelBtn->setObjectName(QStringLiteral("continuityCancelBtn"));
    m_cancelBtn->setMinimumHeight(26);
    m_cancelBtn->setEnabled(false);
    connect(m_cancelBtn, &QPushButton::clicked, this, &ContinuityCheckDialog::onCancelClicked);
    ctrlGrid->addWidget(m_cancelBtn, 0, 6);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("灵敏度:"), ctrlFrame), 1, 0);
    m_sensitivityCombo = new QComboBox(ctrlFrame);
    m_sensitivityCombo->setObjectName(QStringLiteral("continuitySensitivityCombo"));
    m_sensitivityCombo->addItem(QStringLiteral("严格（低噪连续波）"), int(ContinuitySensitivity::Strict));
    m_sensitivityCombo->addItem(QStringLiteral("标准（推荐）"), int(ContinuitySensitivity::Standard));
    m_sensitivityCombo->addItem(QStringLiteral("宽松（高噪/陡峭信号）"), int(ContinuitySensitivity::Relaxed));
    m_sensitivityCombo->addItem(QStringLiteral("自定义跳变阈值"), int(ContinuitySensitivity::Custom));
    m_sensitivityCombo->setCurrentIndex(1);
    connect(m_sensitivityCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ContinuityCheckDialog::onSensitivityChanged);
    ctrlGrid->addWidget(m_sensitivityCombo, 1, 1);

    auto *customWrap = new QWidget(ctrlFrame);
    auto *customLay = new QHBoxLayout(customWrap);
    customLay->setContentsMargins(0, 0, 0, 0);
    customLay->setSpacing(4);
    m_customStepLbl = new QLabel(QStringLiteral("ΔV >"), customWrap);
    m_customStepSpin = new QDoubleSpinBox(customWrap);
    m_customStepSpin->setObjectName(QStringLiteral("continuityCustomStepSpin"));
    m_customStepSpin->setRange(0.0001, 10000.0);
    m_customStepSpin->setDecimals(4);
    m_customStepSpin->setSingleStep(0.1);
    m_customStepSpin->setValue(0.5);
    m_customStepSpin->setSuffix(QStringLiteral(" V"));
    m_customStepLbl->setEnabled(false);
    m_customStepSpin->setEnabled(false);
    customLay->addWidget(m_customStepLbl);
    customLay->addWidget(m_customStepSpin, 1);
    ctrlGrid->addWidget(customWrap, 1, 2);

    auto *chkWrap = new QWidget(ctrlFrame);
    auto *chkLay = new QHBoxLayout(chkWrap);
    chkLay->setContentsMargins(0, 0, 0, 0);
    chkLay->setSpacing(10);
    m_slopeCheck = new QCheckBox(QStringLiteral("斜率/相位折点"), chkWrap);
    m_slopeCheck->setChecked(true);
    m_slopeCheck->setToolTip(QStringLiteral("检测过零反向斜率等相邻差较小但二阶线性预测残差突变的断点"));
    m_flatlineCheck = new QCheckBox(QStringLiteral("异常平直卡死"), chkWrap);
    m_flatlineCheck->setChecked(true);
    m_flatlineCheck->setToolTip(QStringLiteral("检测波形中间区段持续 64 点以上完全相等的死值/零填充异常"));
    chkLay->addWidget(m_slopeCheck);
    chkLay->addWidget(m_flatlineCheck);
    chkLay->addStretch(1);
    ctrlGrid->addWidget(chkWrap, 1, 3, 1, 2);

    m_exportBtn = new QPushButton(QStringLiteral("导出 CSV..."), ctrlFrame);
    m_exportBtn->setObjectName(QStringLiteral("continuityExportBtn"));
    m_exportBtn->setMinimumHeight(26);
    m_exportBtn->setEnabled(false);
    connect(m_exportBtn, &QPushButton::clicked, this, &ContinuityCheckDialog::onExportClicked);
    ctrlGrid->addWidget(m_exportBtn, 1, 5, 1, 2);

    ctrlGrid->setColumnStretch(1, 2);
    ctrlGrid->setColumnStretch(2, 2);
    ctrlGrid->setColumnStretch(4, 2);
    root->addWidget(ctrlFrame);

    // 进度条
    m_progressBar = new QProgressBar(this);
    m_progressBar->setObjectName(QStringLiteral("continuityProgressBar"));
    m_progressBar->setRange(0, 100);
    m_progressBar->setFixedHeight(18);
    m_progressBar->hide();
    root->addWidget(m_progressBar);

    // 健康摘要卡片
    m_summaryCard = new QFrame(this);
    m_summaryCard->setObjectName(QStringLiteral("continuitySummaryCard"));
    m_summaryCard->setStyleSheet(QStringLiteral(
        "QFrame#continuitySummaryCard { background:#101A28; border:1px solid #2A3F57;"
        " border-left:4px solid #39A5C8; border-radius:2px; }"));
    auto *sumLay = new QVBoxLayout(m_summaryCard);
    sumLay->setContentsMargins(10, 8, 10, 8);
    sumLay->setSpacing(4);

    m_headlineLbl = new QLabel(QStringLiteral("点击“开始检测”检查波形是否存在跳变断点、斜率折点、平直卡死或采样率不足"), m_summaryCard);
    m_headlineLbl->setObjectName(QStringLiteral("continuityHeadline"));
    m_headlineLbl->setStyleSheet(QStringLiteral("color:#EAF6FC; font-size:13px; font-weight:bold;"));
    m_headlineLbl->setWordWrap(true);
    sumLay->addWidget(m_headlineLbl);

    m_detailLbl = new QLabel(m_summaryCard);
    m_detailLbl->setObjectName(QStringLiteral("continuityDetail"));
    m_detailLbl->setStyleSheet(QStringLiteral(
        "color:#A9C0D6; font-family:\"Consolas\", \"Microsoft YaHei\", monospace; font-size:11px;"));
    m_detailLbl->setWordWrap(true);
    m_detailLbl->hide();
    sumLay->addWidget(m_detailLbl);

    m_warningLbl = new QLabel(m_summaryCard);
    m_warningLbl->setObjectName(QStringLiteral("continuityWarnings"));
    m_warningLbl->setStyleSheet(QStringLiteral(
        "color:#FDE68A; background:#231D11; border:1px solid #59461E; border-radius:2px;"
        " padding:5px 8px; font-size:11px;"));
    m_warningLbl->setWordWrap(true);
    m_warningLbl->hide();
    sumLay->addWidget(m_warningLbl);
    root->addWidget(m_summaryCard);

    // 异常明细表
    m_table = new QTableWidget(0, 8, this);
    m_table->setObjectName(QStringLiteral("continuityEventsTable"));
    m_table->setAlternatingRowColors(true);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->verticalHeader()->setVisible(false);
    m_table->verticalHeader()->setDefaultSectionSize(22);
    m_table->setHorizontalHeaderLabels({
        QStringLiteral("#"),
        QStringLiteral("通道"),
        QStringLiteral("样点索引"),
        QStringLiteral("时刻"),
        QStringLiteral("异常类型"),
        QStringLiteral("跳变 ΔV"),
        QStringLiteral("预测残差"),
        QStringLiteral("距上一断点")
    });
    m_table->horizontalHeader()->setStretchLastSection(true);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Interactive);
    m_table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(6, QHeaderView::ResizeToContents);
    m_table->setColumnWidth(3, 165);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &ContinuityCheckDialog::updateActionStates);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this](int, int) { onJumpSelected(); });
    root->addWidget(m_table, 1);

    // 底部导航操作栏
    auto *bottomRow = new QHBoxLayout;
    bottomRow->setSpacing(8);
    m_footerLbl = new QLabel(QStringLiteral("提示：双击异常行或点击“定位到波形”可直接在主视图中跳转至该断点"), this);
    m_footerLbl->setStyleSheet(QStringLiteral("color:#7F98B2; font-size:11px;"));
    bottomRow->addWidget(m_footerLbl, 1);

    m_jumpBtn = new QPushButton(QStringLiteral("定位到波形"), this);
    m_jumpBtn->setObjectName(QStringLiteral("continuityJumpBtn"));
    m_jumpBtn->setEnabled(false);
    connect(m_jumpBtn, &QPushButton::clicked, this, &ContinuityCheckDialog::onJumpSelected);
    bottomRow->addWidget(m_jumpBtn);

    auto *closeBtn = new QPushButton(QStringLiteral("关闭"), this);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::close);
    bottomRow->addWidget(closeBtn);
    root->addLayout(bottomRow);
}

void ContinuityCheckDialog::setContext(const ContinuityCheckContext &ctx, bool autoStart)
{
    cancelCheck();
    if (m_watcher.isRunning())
        m_watcher.waitForFinished();

    m_ctx = ctx;
    m_report = ContinuityReport{};
    m_table->setRowCount(0);
    m_detailLbl->hide();
    m_warningLbl->hide();
    m_progressBar->hide();
    m_summaryCard->setStyleSheet(QStringLiteral(
        "QFrame#continuitySummaryCard { background:#101A28; border:1px solid #2A3F57;"
        " border-left:4px solid #39A5C8; border-radius:2px; }"));
    m_headlineLbl->setText(QStringLiteral("准备就绪，点击“开始检测”执行波形连续性分析"));
    m_headlineLbl->setStyleSheet(QStringLiteral("color:#EAF6FC; font-size:13px; font-weight:bold;"));

    populateControlsFromContext();
    updateActionStates();

    if (autoStart)
        startCheck();
}

void ContinuityCheckDialog::populateControlsFromContext()
{
    m_scopeCombo->clear();
    m_channelCombo->clear();

    if (m_ctx.isSmbRecord && m_ctx.smbRecord) {
        const auto &rec = *m_ctx.smbRecord;
        const auto &info = rec.info;
        const quint64 totalPts = rec.totalPoints;
        const quint64 viewPts = (m_ctx.smbViewEndPoint > m_ctx.smbViewFirstPoint)
                                    ? (m_ctx.smbViewEndPoint - m_ctx.smbViewFirstPoint) : 0ULL;
        const double rate = double(info.sampleRate);
        const QString fullDur = (rate > 0.0)
            ? ScopeDsp::formatSiValue(double(totalPts) / rate, QStringLiteral("s"), 4)
            : QStringLiteral("--");
        const QString viewDur = (rate > 0.0 && viewPts > 0)
            ? ScopeDsp::formatSiValue(double(viewPts) / rate, QStringLiteral("s"), 4)
            : QStringLiteral("--");

        m_sourceLbl->setText(QStringLiteral("数据源：测试 %1 · %2 · %3 × %4 路（共 %5，%6）")
            .arg(info.recordId)
            .arg(rec.round ? QStringLiteral("第 %1 次触发").arg(rec.round)
                           : (info.finite ? QStringLiteral("触发采集") : QStringLiteral("连续采集")))
            .arg(ScopeDsp::formatSiValue(rate, QStringLiteral("Hz"), 4))
            .arg(qPopulationCount(info.channelMask))
            .arg(formatPointCountShort(totalPts), fullDur));

        m_scopeCombo->addItem(QStringLiteral("完整记录（全文件后台扫描 · %1 / %2）")
                                  .arg(formatPointCountShort(totalPts), fullDur), 0);
        if (viewPts > 0) {
            m_scopeCombo->addItem(QStringLiteral("当前视窗（%1 / %2）")
                                      .arg(formatPointCountShort(viewPts), viewDur), 1);
        }
        // 记录在 250M 点（~500 MB/路）以内默认全文件扫描；更大记录默认先检当前视窗，用户可一键切全记录
        if (totalPts > 250000000ULL && m_scopeCombo->count() > 1)
            m_scopeCombo->setCurrentIndex(1);
        else
            m_scopeCombo->setCurrentIndex(0);

        const quint32 visibleMask = (m_ctx.smbVisibleMask & info.channelMask)
                                        ? (m_ctx.smbVisibleMask & info.channelMask)
                                        : info.channelMask;
        m_channelCombo->addItem(QStringLiteral("当前显示通道 (%1 路)").arg(qPopulationCount(visibleMask)),
                                quint32(visibleMask));
        if (visibleMask != info.channelMask) {
            m_channelCombo->addItem(QStringLiteral("记录全部通道 (%1 路)").arg(qPopulationCount(info.channelMask)),
                                    quint32(info.channelMask));
        }
        for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch) {
            const quint32 bit = 1u << ch;
            if (!(info.channelMask & bit)) continue;
            const QString name = (ch < m_ctx.smbChannelNames.size() && !m_ctx.smbChannelNames.at(ch).isEmpty())
                                     ? m_ctx.smbChannelNames.at(ch)
                                     : QStringLiteral("CH%1").arg(ch);
            m_channelCombo->addItem(name, bit);
        }
    } else {
        const quint64 pts = m_ctx.memoryChannels.isEmpty()
                                ? 0ULL : quint64(m_ctx.memoryChannels.first().sampleCount());
        const QString dur = (m_ctx.sampleRateHz > 0.0 && pts > 0)
            ? ScopeDsp::formatSiValue(double(pts) / m_ctx.sampleRateHz, QStringLiteral("s"), 4)
            : QStringLiteral("--");
        const QString title = m_ctx.sourceTitle.isEmpty() ? QStringLiteral("当前波形") : m_ctx.sourceTitle;
        m_sourceLbl->setText(QStringLiteral("数据源：%1 · %2 · %3 路（%4，%5）")
            .arg(title)
            .arg(m_ctx.sampleRateHz > 0.0
                     ? ScopeDsp::formatSiValue(m_ctx.sampleRateHz, QStringLiteral("Hz"), 4)
                     : QStringLiteral("--"))
            .arg(m_ctx.memoryChannels.size())
            .arg(formatPointCountShort(pts), dur));

        m_scopeCombo->addItem(QStringLiteral("当前捕获缓冲（%1 / %2）")
                                  .arg(formatPointCountShort(pts), dur), 0);

        if (m_ctx.memoryChannels.size() > 1) {
            m_channelCombo->addItem(QStringLiteral("全部显示通道 (%1 路)").arg(m_ctx.memoryChannels.size()), -1);
        }
        for (int i = 0; i < m_ctx.memoryChannels.size(); ++i) {
            m_channelCombo->addItem(m_ctx.memoryChannels.at(i).name, i);
        }
    }
}

ContinuityCheckOptions ContinuityCheckDialog::currentOptions() const
{
    ContinuityCheckOptions opts;
    opts.sensitivity = static_cast<ContinuitySensitivity>(m_sensitivityCombo->currentData().toInt());
    opts.customStepThresholdV = m_customStepSpin->value();
    opts.detectSlopeBreak = m_slopeCheck->isChecked();
    opts.detectFlatline = m_flatlineCheck->isChecked();
    return opts;
}

void ContinuityCheckDialog::onSensitivityChanged(int)
{
    const bool isCustom = (m_sensitivityCombo->currentData().toInt() == int(ContinuitySensitivity::Custom));
    m_customStepLbl->setEnabled(isCustom);
    m_customStepSpin->setEnabled(isCustom);
}

void ContinuityCheckDialog::onStartClicked()
{
    startCheck();
}

void ContinuityCheckDialog::onCancelClicked()
{
    cancelCheck();
}

void ContinuityCheckDialog::startCheck()
{
    if (m_running) return;

    const ContinuityCheckOptions opts = currentOptions();
    m_cancelFlag = std::make_shared<std::atomic_bool>(false);
    auto cancelFlag = m_cancelFlag;
    QPointer<ContinuityCheckDialog> self(this);

    m_running = true;
    m_progressBar->setValue(0);
    m_progressBar->setFormat(QStringLiteral("正在准备扫描... %p%"));
    m_progressBar->show();
    m_headlineLbl->setText(QStringLiteral("正在扫描波形连续性，请稍候..."));
    m_headlineLbl->setStyleSheet(QStringLiteral("color:#7DD3FC; font-size:13px; font-weight:bold;"));
    m_warningLbl->hide();
    updateActionStates();

    if (m_ctx.isSmbRecord && m_ctx.smbRecord) {
        const auto rec = m_ctx.smbRecord;
        const bool viewOnly = (m_scopeCombo->currentData().toInt() == 1);
        const quint64 firstPt = viewOnly ? m_ctx.smbViewFirstPoint : 0ULL;
        const quint64 endPt = viewOnly ? m_ctx.smbViewEndPoint : rec->totalPoints;
        const quint32 mask = m_channelCombo->currentData().toUInt();
        const auto probes = m_ctx.smbProbeFactors;
        const auto invs = m_ctx.smbInvertedFlags;
        const auto names = m_ctx.smbChannelNames;
        const auto units = m_ctx.smbUnits;

        m_watcher.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
            [rec, firstPt, endPt, mask, opts, probes, invs, names, units, cancelFlag, self]() -> ContinuityReport {
                return scanSmbRecordContinuity(
                    *rec, firstPt, endPt, mask, opts, probes, invs, names, units, cancelFlag.get(),
                    [self](int pct, quint64 donePts, quint64 totalPts) {
                        if (!self) return;
                        QMetaObject::invokeMethod(self, [self, pct, donePts, totalPts]() {
                            if (self) self->onWorkerProgress(pct, donePts, totalPts);
                        }, Qt::QueuedConnection);
                    });
            }));
    } else {
        const auto ctxCopy = m_ctx;
        const int selIdx = m_channelCombo->currentData().toInt();

        m_watcher.setFuture(QtConcurrent::run(ScopeThreadPools::computePool(),
            [ctxCopy, selIdx, opts, cancelFlag, self]() -> ContinuityReport {
                ContinuityReport report;
                report.isSmbRecord = false;
                report.sourceName = ctxCopy.sourceTitle.isEmpty()
                                        ? QStringLiteral("当前波形") : ctxCopy.sourceTitle;
                report.nominalSampleRateHz = ctxCopy.sampleRateHz;
                report.hasAbsoluteTime = ctxCopy.hasAbsoluteTime && ctxCopy.baseUtcEpochNs >= 0;

                QVector<int> indices;
                if (selIdx < 0) {
                    for (int i = 0; i < ctxCopy.memoryChannels.size(); ++i) indices.append(i);
                } else if (selIdx < ctxCopy.memoryChannels.size()) {
                    indices.append(selIdx);
                }
                if (indices.isEmpty()) {
                    report.error = QStringLiteral("当前没有可供检测的通道波形数据");
                    return report;
                }

                quint64 totalPtsAll = 0;
                for (int idx : indices) totalPtsAll += quint64(ctxCopy.memoryChannels.at(idx).sampleCount());
                quint64 doneAll = 0;
                const qint64 baseUtcNs = ctxCopy.hasAbsoluteTime ? ctxCopy.baseUtcEpochNs : -1;

                for (int idx : indices) {
                    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                        report.cancelled = true;
                        return report;
                    }
                    const auto &mc = ctxCopy.memoryChannels.at(idx);
                    ContinuityStreamAnalyzer analyzer;
                    analyzer.configure(mc.channel, mc.name, mc.unit, ctxCopy.sampleRateHz, mc.rangeV,
                                       opts, mc.timeBaseOffsetMs, baseUtcNs, mc.baseSampleIndex);

                    constexpr int kChunkPts = 262144;
                    if (!mc.samples.isEmpty()) {
                        const int n = mc.samples.size();
                        const int calN = qMin(n, qBound(1024, opts.calibrationMaxSamples, 262144));
                        analyzer.feedCalibration(mc.samples.constData(), calN);
                        analyzer.finalizeCalibration();
                        for (int off = 0; off < n; off += kChunkPts) {
                            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                                report.cancelled = true;
                                return report;
                            }
                            const int cnt = qMin(kChunkPts, n - off);
                            analyzer.feedScanChunk(mc.samples.constData() + off, cnt,
                                                   mc.baseSampleIndex + quint64(off));
                            doneAll += quint64(cnt);
                            if (self && totalPtsAll > 0) {
                                const int pct = qBound(1, int((doneAll * 100ULL) / totalPtsAll), 100);
                                QMetaObject::invokeMethod(self, [self, pct, doneAll, totalPtsAll]() {
                                    if (self) self->onWorkerProgress(pct, doneAll, totalPtsAll);
                                }, Qt::QueuedConnection);
                            }
                        }
                    } else if (!mc.rawSamples.isEmpty()) {
                        const int n = mc.rawSamples.size();
                        const qint16 *rawPtr = mc.rawSamples.constData();
                        const ChannelConditionParams &cp = mc.condParams;
                        const bool needFilter = (cp.bwLimitHz > 0 && cp.sampleRate > 0.0);
                        const bool grounded = (cp.coupling == CouplingMode::GND);
                        const bool softAc = (cp.coupling == CouplingMode::AC && !cp.hardwareAcApplied);
                        const double scale = ScopeDsp::effectiveScale(cp);

                        if (!needFilter && !grounded) {
                            double effOffset = cp.offsetV;
                            if (softAc) {
                                qint64 sumCode = 0;
                                for (int i = 0; i < n; ++i) sumCode += rawPtr[i];
                                effOffset = -(double(sumCode) / double(n)) * scale;
                            }
                            const int calN = qMin(n, qBound(1024, opts.calibrationMaxSamples, 262144));
                            analyzer.feedCalibrationInt16(rawPtr, calN, scale, effOffset);
                            analyzer.finalizeCalibration();
                            for (int off = 0; off < n; off += kChunkPts) {
                                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                                    report.cancelled = true;
                                    return report;
                                }
                                const int cnt = qMin(kChunkPts, n - off);
                                analyzer.feedScanChunkInt16(rawPtr + off, cnt,
                                                            mc.baseSampleIndex + quint64(off),
                                                            scale, effOffset);
                                doneAll += quint64(cnt);
                                if (self && totalPtsAll > 0) {
                                    const int pct = qBound(1, int((doneAll * 100ULL) / totalPtsAll), 100);
                                    QMetaObject::invokeMethod(self, [self, pct, doneAll, totalPtsAll]() {
                                        if (self) self->onWorkerProgress(pct, doneAll, totalPtsAll);
                                    }, Qt::QueuedConnection);
                                }
                            }
                        } else {
                            // GND 或带低通滤波：在后台工作线程完成条件化并分块扫描，绝不阻塞 UI
                            const QVector<double> phys = ScopeDsp::conditionSamples(rawPtr, n, cp);
                            const int calN = qMin(n, qBound(1024, opts.calibrationMaxSamples, 262144));
                            analyzer.feedCalibration(phys.constData(), calN);
                            analyzer.finalizeCalibration();
                            for (int off = 0; off < n; off += kChunkPts) {
                                if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                                    report.cancelled = true;
                                    return report;
                                }
                                const int cnt = qMin(kChunkPts, n - off);
                                analyzer.feedScanChunk(phys.constData() + off, cnt,
                                                       mc.baseSampleIndex + quint64(off));
                                doneAll += quint64(cnt);
                                if (self && totalPtsAll > 0) {
                                    const int pct = qBound(1, int((doneAll * 100ULL) / totalPtsAll), 100);
                                    QMetaObject::invokeMethod(self, [self, pct, doneAll, totalPtsAll]() {
                                        if (self) self->onWorkerProgress(pct, doneAll, totalPtsAll);
                                    }, Qt::QueuedConnection);
                                }
                            }
                        }
                    }

                    analyzer.finalizeScan();
                    const ContinuityChannelSummary sum = analyzer.summary();
                    report.channels.append(sum);
                    report.scannedPointsPerChannel = qMax(report.scannedPointsPerChannel, sum.totalSamples);
                    if (sum.hasPeriodicSpacing() && ctxCopy.sampleRateHz > 0.0) {
                        const double spSec = double(sum.dominantSpacingPts) / ctxCopy.sampleRateHz;
                        report.warnings.append(QStringLiteral(
                            "%1 检测到周期性断点：主间隔 %2 点（%3）")
                            .arg(sum.channelName)
                            .arg(sum.dominantSpacingPts)
                            .arg(ScopeDsp::formatSiValue(spSec, QStringLiteral("s"), 4)));
                    }
                    for (const auto &ev : analyzer.events()) report.events.append(ev);
                }

                std::sort(report.events.begin(), report.events.end(),
                          [](const ContinuityEvent &a, const ContinuityEvent &b) {
                              if (a.sampleIndex != b.sampleIndex) return a.sampleIndex < b.sampleIndex;
                              return a.channel < b.channel;
                          });
                return report;
            }));
    }
}

void ContinuityCheckDialog::cancelCheck()
{
    if (m_cancelFlag)
        m_cancelFlag->store(true, std::memory_order_relaxed);
    if (m_running) {
        m_cancelBtn->setEnabled(false);
        m_headlineLbl->setText(QStringLiteral("正在取消扫描..."));
    }
}

void ContinuityCheckDialog::onWorkerProgress(int percent, quint64 donePts, quint64 totalPts)
{
    if (!m_running) return;
    m_progressBar->setValue(qBound(0, percent, 100));
    m_progressBar->setFormat(QStringLiteral("已扫描 %1 / %2 (%p%)")
                                 .arg(formatPointCountShort(donePts), formatPointCountShort(totalPts)));
}

void ContinuityCheckDialog::onWorkerFinished()
{
    m_running = false;
    m_progressBar->hide();
    m_report = m_watcher.result();
    renderReport(m_report);
    updateActionStates();
    emit checkFinished(m_report);
}

QString ContinuityCheckDialog::formatEventTime(const ContinuityEvent &ev) const
{
    if (m_report.hasAbsoluteTime && ev.utcEpochNs >= 0) {
        return formatDisplayEpochNsClock(ev.utcEpochNs, 9, false);
    }
    return ScopeDsp::formatSiValue(ev.timeMs * 1e-3, QStringLiteral("s"), 6);
}

void ContinuityCheckDialog::refreshDisplayTimeZone()
{
    if (m_report.hasAbsoluteTime) {
        m_table->setHorizontalHeaderItem(
            3, new QTableWidgetItem(QStringLiteral("时刻 (%1)").arg(displayTimeZoneShortLabel())));
    } else {
        m_table->setHorizontalHeaderItem(3, new QTableWidgetItem(QStringLiteral("相对时刻")));
    }
    const int rows = qMin(m_table->rowCount(), m_report.events.size());
    for (int r = 0; r < rows; ++r) {
        if (auto *item = m_table->item(r, 3))
            item->setText(formatEventTime(m_report.events.at(r)));
    }
}

void ContinuityCheckDialog::renderReport(const ContinuityReport &report)
{
    m_table->setRowCount(0);

    if (report.cancelled) {
        m_summaryCard->setStyleSheet(QStringLiteral(
            "QFrame#continuitySummaryCard { background:#181D27; border:1px solid #4A5568;"
            " border-left:4px solid #94A3B8; border-radius:2px; }"));
        m_headlineLbl->setText(QStringLiteral("扫描已取消"));
        m_headlineLbl->setStyleSheet(QStringLiteral("color:#CBD5E1; font-size:13px; font-weight:bold;"));
        m_detailLbl->hide();
        m_warningLbl->hide();
        return;
    }

    if (!report.error.isEmpty()) {
        m_summaryCard->setStyleSheet(QStringLiteral(
            "QFrame#continuitySummaryCard { background:#241317; border:1px solid #6E2F3B;"
            " border-left:4px solid #F87171; border-radius:2px; }"));
        m_headlineLbl->setText(QStringLiteral("检测未能完成：%1").arg(report.error));
        m_headlineLbl->setStyleSheet(QStringLiteral("color:#FCA5A5; font-size:13px; font-weight:bold;"));
        m_detailLbl->hide();
        m_warningLbl->hide();
        return;
    }

    const quint64 totalAnom = report.totalAnomalies();
    const bool healthy = report.isHealthy();

    if (healthy) {
        m_summaryCard->setStyleSheet(QStringLiteral(
            "QFrame#continuitySummaryCard { background:#0F201D; border:1px solid #1E5649;"
            " border-left:4px solid #2DD4BF; border-radius:2px; }"));
        m_headlineLbl->setText(QStringLiteral("✔ 波形连续，未检测到跳变断点或丢点异常"));
        m_headlineLbl->setStyleSheet(QStringLiteral("color:#5EEAD4; font-size:13px; font-weight:bold;"));
    } else if (totalAnom > 0) {
        m_summaryCard->setStyleSheet(QStringLiteral(
            "QFrame#continuitySummaryCard { background:#241317; border:1px solid #6E2F3B;"
            " border-left:4px solid #F87171; border-radius:2px; }"));
        m_headlineLbl->setText(QStringLiteral("✖ 检测到 %1 处波形不连续异常（%2）")
            .arg(QLocale().toString(totalAnom))
            .arg(report.rateShortfall ? QStringLiteral("且实测采样率低于标称值")
                                      : QStringLiteral("请查看下方断点定位")));
        m_headlineLbl->setStyleSheet(QStringLiteral("color:#FCA5A5; font-size:13px; font-weight:bold;"));
    } else {
        m_summaryCard->setStyleSheet(QStringLiteral(
            "QFrame#continuitySummaryCard { background:#231D11; border:1px solid #664D1E;"
            " border-left:4px solid #FBBF24; border-radius:2px; }"));
        m_headlineLbl->setText(QStringLiteral("⚠ 波形样点未触发跳变阈值，但存在采样率或硬件完整性告警"));
        m_headlineLbl->setStyleSheet(QStringLiteral("color:#FDE68A; font-size:13px; font-weight:bold;"));
    }

    QStringList detailLines;
    const QString scanDur = (report.nominalSampleRateHz > 0.0)
        ? ScopeDsp::formatSiValue(double(report.scannedPointsPerChannel) / report.nominalSampleRateHz,
                                  QStringLiteral("s"), 4)
        : QStringLiteral("--");
    QString line0 = QStringLiteral("已扫描：%1/路（%2）  ·  标称采样率：%3")
        .arg(QLocale().toString(report.scannedPointsPerChannel), scanDur,
             report.nominalSampleRateHz > 0.0
                 ? ScopeDsp::formatSiValue(report.nominalSampleRateHz, QStringLiteral("Hz"), 4)
                 : QStringLiteral("--"));
    if (report.actualSampleRateHz > 0.0) {
        line0 += QStringLiteral("  ·  实测采样率：%1")
            .arg(ScopeDsp::formatSiValue(report.actualSampleRateHz, QStringLiteral("Hz"), 4));
    }
    if (report.isSmbRecord) {
        line0 += QStringLiteral("  ·  硬件溢出：%1  ·  环缓阻塞：%2")
            .arg(report.fifoOverflows).arg(report.ringStalls);
    }
    detailLines.append(line0);

    bool anyTruncated = false;
    for (const auto &ch : report.channels) {
        if (ch.eventsTruncated) anyTruncated = true;
        QString chLine = QStringLiteral("%1：跳变 %2 / 折点 %3 / 卡死 %4  |  基线 P99(|ΔV|)=%5  阈值=%6  最大|ΔV|=%7")
            .arg(ch.channelName)
            .arg(ch.stepJumpCount)
            .arg(ch.slopeBreakCount)
            .arg(ch.flatlineCount)
            .arg(ScopeDsp::formatSiValue(ch.baselineStepP99, ch.unit, 3),
                 ScopeDsp::formatSiValue(ch.stepThresholdV, ch.unit, 3),
                 ScopeDsp::formatSiValue(ch.maxAbsStepV, ch.unit, 3));
        if (ch.hasPeriodicSpacing() && report.nominalSampleRateHz > 0.0) {
            chLine += QStringLiteral("  |  主间隔 %1 点 (%2)")
                .arg(ch.dominantSpacingPts)
                .arg(ScopeDsp::formatSiValue(double(ch.dominantSpacingPts) / report.nominalSampleRateHz,
                                             QStringLiteral("s"), 4));
        }
        detailLines.append(chLine);
    }
    m_detailLbl->setText(detailLines.join(QLatin1Char('\n')));
    m_detailLbl->show();

    if (!report.warnings.isEmpty()) {
        QStringList bullets;
        for (const QString &w : report.warnings) bullets.append(QStringLiteral("⚠ ") + w);
        m_warningLbl->setText(bullets.join(QLatin1Char('\n')));
        m_warningLbl->show();
    } else {
        m_warningLbl->hide();
    }

    // 填充明细表
    m_table->setHorizontalHeaderItem(
        3, new QTableWidgetItem(report.hasAbsoluteTime
                                    ? QStringLiteral("时刻 (%1)").arg(displayTimeZoneShortLabel())
                                    : QStringLiteral("相对时刻")));

    m_table->setUpdatesEnabled(false);
    m_table->setRowCount(report.events.size());
    const QFont monoFont(QStringLiteral("Consolas"), 9);
    for (int r = 0; r < report.events.size(); ++r) {
        const auto &ev = report.events.at(r);

        auto makeItem = [&](const QString &text, Qt::Alignment align = Qt::AlignLeft | Qt::AlignVCenter,
                            bool mono = true, const QColor &fg = QColor()) {
            auto *it = new QTableWidgetItem(text);
            it->setTextAlignment(int(align));
            if (mono) it->setFont(monoFont);
            if (fg.isValid()) it->setForeground(fg);
            return it;
        };

        const QColor kindColor = (ev.kind == ContinuityAnomalyKind::StepJump)
            ? QColor(QStringLiteral("#FCA5A5"))
            : (ev.kind == ContinuityAnomalyKind::SlopeBreak)
                ? QColor(QStringLiteral("#FDE68A"))
                : QColor(QStringLiteral("#C4B5FD"));

        const QString kindText = (ev.kind == ContinuityAnomalyKind::FlatlineStuck)
            ? QStringLiteral("%1 (%2点)").arg(ScopeDsp::continuityAnomalyKindName(ev.kind)).arg(ev.runLength)
            : ScopeDsp::continuityAnomalyKindName(ev.kind);

        QString gapText = QStringLiteral("—");
        if (ev.gapFromPrevPts > 0) {
            if (report.nominalSampleRateHz > 0.0) {
                gapText = QStringLiteral("%1 点 (%2)")
                    .arg(ev.gapFromPrevPts)
                    .arg(ScopeDsp::formatSiValue(double(ev.gapFromPrevPts) / report.nominalSampleRateHz,
                                                 QStringLiteral("s"), 4));
            } else {
                gapText = QStringLiteral("%1 点").arg(ev.gapFromPrevPts);
            }
        }

        m_table->setItem(r, 0, makeItem(QString::number(r + 1), Qt::AlignRight | Qt::AlignVCenter));
        m_table->setItem(r, 1, makeItem(ev.channelName, Qt::AlignCenter, true, QColor(QStringLiteral("#7DD3FC"))));
        m_table->setItem(r, 2, makeItem(QLocale().toString(ev.sampleIndex), Qt::AlignRight | Qt::AlignVCenter));
        m_table->setItem(r, 3, makeItem(formatEventTime(ev), Qt::AlignRight | Qt::AlignVCenter));
        m_table->setItem(r, 4, makeItem(kindText, Qt::AlignCenter, false, kindColor));
        m_table->setItem(r, 5, makeItem(ScopeDsp::formatSiValue(ev.stepDelta, ev.unit, 4),
                                        Qt::AlignRight | Qt::AlignVCenter));
        m_table->setItem(r, 6, makeItem(ScopeDsp::formatSiValue(ev.predictedResidual, ev.unit, 4),
                                        Qt::AlignRight | Qt::AlignVCenter));
        m_table->setItem(r, 7, makeItem(gapText, Qt::AlignRight | Qt::AlignVCenter));
    }
    m_table->setUpdatesEnabled(true);

    if (anyTruncated) {
        m_footerLbl->setText(QStringLiteral("明细表仅展示前 %1 条异常记录，上方摘要为全区间精确计数；双击任意行可跳转至断点")
            .arg(QLocale().toString(report.events.size())));
    } else if (!report.events.isEmpty()) {
        m_footerLbl->setText(QStringLiteral("共列出 %1 条异常断点；双击任意行或点击“定位到波形”即可放大查看")
            .arg(QLocale().toString(report.events.size())));
    } else {
        m_footerLbl->setText(QStringLiteral("当前检测区间未发现异常断点"));
    }
}

void ContinuityCheckDialog::updateActionStates()
{
    const bool hasSource = (m_ctx.isSmbRecord && m_ctx.smbRecord) || !m_ctx.memoryChannels.isEmpty();
    m_startBtn->setEnabled(!m_running && hasSource);
    m_cancelBtn->setEnabled(m_running);
    m_scopeCombo->setEnabled(!m_running);
    m_channelCombo->setEnabled(!m_running);
    m_sensitivityCombo->setEnabled(!m_running);
    const bool isCustom = (m_sensitivityCombo->currentData().toInt() == int(ContinuitySensitivity::Custom));
    m_customStepLbl->setEnabled(!m_running && isCustom);
    m_customStepSpin->setEnabled(!m_running && isCustom);
    m_slopeCheck->setEnabled(!m_running);
    m_flatlineCheck->setEnabled(!m_running);

    const bool hasReport = !m_running && !m_report.cancelled && m_report.error.isEmpty() &&
                           !m_report.channels.isEmpty();
    m_exportBtn->setEnabled(hasReport);

    const int row = m_table->currentRow();
    m_jumpBtn->setEnabled(!m_running && row >= 0 && row < m_report.events.size());
}

double ContinuityCheckDialog::recommendedWindowMsForEvent(const ContinuityEvent &ev) const
{
    const double rate = m_report.nominalSampleRateHz;
    if (rate <= 0.0) return 0.1;

    quint64 wantPts = 2048ULL;
    if (ev.kind == ContinuityAnomalyKind::FlatlineStuck) {
        wantPts = qBound<quint64>(512ULL, quint64(ev.runLength) * 4ULL, 16384ULL);
    } else {
        for (const auto &ch : m_report.channels) {
            if (ch.channel == ev.channel && ch.hasPeriodicSpacing()) {
                wantPts = qBound<quint64>(512ULL, ch.dominantSpacingPts * 2ULL + 1024ULL, 16384ULL);
                break;
            }
        }
    }
    return qMax(0.0001, double(wantPts) * 1000.0 / rate);
}

void ContinuityCheckDialog::onJumpSelected()
{
    const int row = m_table->currentRow();
    if (row < 0 || row >= m_report.events.size()) return;
    const auto &ev = m_report.events.at(row);
    emit jumpToEventRequested(ev, m_report.isSmbRecord, recommendedWindowMsForEvent(ev));
}

bool ContinuityCheckDialog::exportReportCsv(const QString &filePath, QString *errOut) const
{
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QTextStream out(&file);
    out.setCodec("UTF-8");
    out.setGenerateByteOrderMark(true);

    out << "# Waveform Continuity Integrity Report\n";
    out << "# Source," << csvEscape(m_report.sourceName) << "\n";
    out << "# Healthy," << (m_report.isHealthy() ? "true" : "false") << "\n";
    out << "# NominalSampleRateHz," << QString::number(m_report.nominalSampleRateHz, 'f', 3) << "\n";
    if (m_report.actualSampleRateHz > 0.0)
        out << "# ActualSampleRateHz," << QString::number(m_report.actualSampleRateHz, 'f', 3) << "\n";
    out << "# RateShortfall," << (m_report.rateShortfall ? "true" : "false") << "\n";
    out << "# ScannedPointsPerChannel," << m_report.scannedPointsPerChannel << "\n";
    out << "# FifoOverflows," << m_report.fifoOverflows << ",RingStalls," << m_report.ringStalls << "\n";
    out << "# TotalAnomalies," << m_report.totalAnomalies() << "\n";
    for (const auto &ch : m_report.channels) {
        out << "# ChannelSummary," << csvEscape(ch.channelName)
            << ",StepJump=" << ch.stepJumpCount
            << ",SlopeBreak=" << ch.slopeBreakCount
            << ",Flatline=" << ch.flatlineCount
            << ",P99Step=" << QString::number(ch.baselineStepP99, 'g', 6)
            << ",StepThreshold=" << QString::number(ch.stepThresholdV, 'g', 6)
            << ",MaxAbsStep=" << QString::number(ch.maxAbsStepV, 'g', 6);
        if (ch.hasPeriodicSpacing())
            out << ",DominantSpacingPts=" << ch.dominantSpacingPts;
        out << "\n";
    }
    for (const QString &w : m_report.warnings) {
        out << "# Warning," << csvEscape(w) << "\n";
    }

    out << "Index,Channel,SampleIndex,RelativeTimeMs,UtcIso,DisplayTime("
        << displayTimeZoneShortLabel() << "),Kind,PrevValue,CurrValue,StepDelta,PredictedResidual,GapFromPrevPts,RunLength,Unit\n";
    for (int i = 0; i < m_report.events.size(); ++i) {
        const auto &ev = m_report.events.at(i);
        const QString utcIso = (m_report.hasAbsoluteTime && ev.utcEpochNs >= 0)
                                   ? formatUtcEpochNsIso(ev.utcEpochNs) : QString();
        const QString dispTime = (m_report.hasAbsoluteTime && ev.utcEpochNs >= 0)
                                     ? formatDisplayEpochNsIso(ev.utcEpochNs) : QString();
        out << (i + 1) << ','
            << csvEscape(ev.channelName) << ','
            << ev.sampleIndex << ','
            << QString::number(ev.timeMs, 'f', 9) << ','
            << csvEscape(utcIso) << ','
            << csvEscape(dispTime) << ','
            << csvEscape(ScopeDsp::continuityAnomalyKindName(ev.kind)) << ','
            << QString::number(ev.prevValue, 'g', 8) << ','
            << QString::number(ev.currValue, 'g', 8) << ','
            << QString::number(ev.stepDelta, 'g', 8) << ','
            << QString::number(ev.predictedResidual, 'g', 8) << ','
            << ev.gapFromPrevPts << ','
            << ev.runLength << ','
            << csvEscape(ev.unit) << '\n';
    }
    out.flush();
    if (!file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    return true;
}

void ContinuityCheckDialog::onExportClicked()
{
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出波形连续性检测报告"),
        QStringLiteral("continuity_report.csv"),
        QStringLiteral("CSV 表格 (*.csv)"));
    if (path.isEmpty()) return;
    QString err;
    if (!exportReportCsv(path, &err)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"),
                             QStringLiteral("无法保存报告：%1").arg(err));
        return;
    }
    m_footerLbl->setText(QStringLiteral("已导出报告：%1").arg(path));
}

void ContinuityCheckDialog::closeEvent(QCloseEvent *event)
{
    if (m_running) cancelCheck();
    QDialog::closeEvent(event);
}
