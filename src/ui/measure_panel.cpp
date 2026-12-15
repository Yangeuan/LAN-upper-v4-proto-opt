#include "measure_panel.h"

#include "scope_icons.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHelpEvent>
#include <QMenu>
#include <QMessageBox>
#include <QResizeEvent>
#include <QSaveFile>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTextStream>
#include <QTimer>
#include <QToolTip>
#include <QVBoxLayout>
#include <cmath>
#include <functional>

namespace {

constexpr int kSwatchColorRole = Qt::UserRole + 1;

// 抗抖动光标下拉框：从 showPopup() 进入的第一微秒到 hidePopup() 结束全程锁定，
// 避免 Windows 展开动画期间或高频实时刷新期间被 clear()/setItemText() 打断导致弹窗来回跳动。
class StableCursorComboBox final : public QComboBox
{
public:
    explicit StableCursorComboBox(QWidget *parent = nullptr) : QComboBox(parent) {}

    bool isPopupOpen() const
    {
        if (m_popupOpen) return true;
        if (const QAbstractItemView *v = view()) {
            if (v->isVisible()) return true;
            const QWidget *pw = v->window();
            if (pw && pw != window() && pw->isVisible()) return true;
        }
        return false;
    }

    void setOnPopupClosed(std::function<void()> cb) { m_onPopupClosed = std::move(cb); }

    void showPopup() override
    {
        m_popupOpen = true;
        QComboBox::showPopup();
    }

    void hidePopup() override
    {
        QComboBox::hidePopup();
        m_popupOpen = false;
        if (m_onPopupClosed) m_onPopupClosed();
    }

private:
    bool m_popupOpen = false;
    std::function<void()> m_onPopupClosed;
};

struct CursorComboEntry {
    int code = 0;
    QString text;
    QColor color;
    bool hasSwatch = false;
};

bool isComboPopupOpen(const QComboBox *combo)
{
    if (!combo) return false;
    if (const auto *stable = dynamic_cast<const StableCursorComboBox *>(combo))
        return stable->isPopupOpen();
    return combo->view() && combo->view()->isVisible();
}

// 稳定同步下拉框条目：
// 1) 下拉列表展开期间绝不清空/重设条目，彻底避免光标选择时弹窗跳动或收拢；
// 2) 结构未变时仅原位更新变化文本与选中行，避免 clear() 导致焦点/滚动位置抖动。
bool syncCursorComboStable(QComboBox *combo,
                           const QVector<CursorComboEntry> &entries,
                           int targetRow,
                           bool enabled)
{
    if (!combo) return true;
    if (isComboPopupOpen(combo))
        return false; // 延后到弹窗收起后再同步

    const QSignalBlocker blk(combo);
    bool sameStructure = (combo->count() == entries.size());
    if (sameStructure) {
        for (int i = 0; i < entries.size(); ++i) {
            if (combo->itemData(i).toInt() != entries.at(i).code) {
                sameStructure = false;
                break;
            }
        }
    }

    if (sameStructure) {
        for (int i = 0; i < entries.size(); ++i) {
            const auto &e = entries.at(i);
            if (combo->itemText(i) != e.text)
                combo->setItemText(i, e.text);
            const quint32 wantRgb = e.hasSwatch ? e.color.rgba() : 0u;
            const QVariant curRgb = combo->itemData(i, kSwatchColorRole);
            if (!curRgb.isValid() || curRgb.toUInt() != wantRgb) {
                combo->setItemIcon(i, e.hasSwatch ? ScopeIcons::colorSwatch(e.color, 9) : QIcon());
                combo->setItemData(i, wantRgb, kSwatchColorRole);
            }
        }
    } else {
        combo->clear();
        for (int i = 0; i < entries.size(); ++i) {
            const auto &e = entries.at(i);
            if (e.hasSwatch)
                combo->addItem(ScopeIcons::colorSwatch(e.color, 9), e.text, e.code);
            else
                combo->addItem(e.text, e.code);
            combo->setItemData(i, e.hasSwatch ? e.color.rgba() : 0u, kSwatchColorRole);
        }
    }

    const int clampedRow = entries.isEmpty() ? -1 : qBound(0, targetRow, entries.size() - 1);
    if (combo->currentIndex() != clampedRow)
        combo->setCurrentIndex(clampedRow);
    if (combo->isEnabled() != enabled)
        combo->setEnabled(enabled);
    return true;
}

QString csvEscapeCell(const QString &s)
{
    if (s.contains(QLatin1Char(',')) || s.contains(QLatin1Char('"')) || s.contains(QLatin1Char('\n'))) {
        QString out = s;
        out.replace(QLatin1Char('"'), QStringLiteral("\"\""));
        return QLatin1Char('"') + out + QLatin1Char('"');
    }
    return s;
}

QString formatSignedSi(double val, const QString &unit, int sigDigits = 4)
{
    if (!std::isfinite(val)) return QStringLiteral("--");
    const QString raw = ScopeDsp::formatSiValue(val, unit, sigDigits);
    if (val > 0.0 && !raw.startsWith(QLatin1Char('+')) && !raw.startsWith(QLatin1Char('-')))
        return QLatin1Char('+') + raw;
    return raw;
}

} // namespace

MeasurePanel::MeasurePanel(QWidget *parent)
    : QWidget(parent)
{
    m_enabledMetrics = {
        MeasureMetric::Min,
        MeasureMetric::Max,
        MeasureMetric::Mean,
        MeasureMetric::Vpp,
        MeasureMetric::Freq,
        MeasureMetric::Rms
    };

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(2);

    // 紧凑工具带（单一下拉框统一管理区间统计与光标读数，自适应窄边停靠）
    auto *bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("measureControlStrip"));
    auto *barOuter = new QVBoxLayout(bar);
    barOuter->setContentsMargins(4, 2, 4, 2);
    barOuter->setSpacing(2);

    auto *barLayout = new QHBoxLayout;
    barLayout->setContentsMargins(0, 0, 0, 0);
    barLayout->setSpacing(5);

    m_scopeTag = new QLabel(QStringLiteral("屏 1"), bar);
    m_scopeTag->setMinimumWidth(0);
    m_scopeTag->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    m_scopeTag->setStyleSheet(QStringLiteral("color:#8FA9C0; font-size:11px; font-weight:bold;"));
    barLayout->addWidget(m_scopeTag);

    m_rangeCombo = new QComboBox(bar);
    m_rangeCombo->addItems({
        QStringLiteral("最近样点"),
        QStringLiteral("当前视窗"),
        QStringLiteral("光标之间"),
        QStringLiteral("全部样点"),
        QStringLiteral("单光标读数"),
        QStringLiteral("双光标对比"),
        QStringLiteral("全部光标")
    });
    // 默认采用“当前视窗”（所见即所测），避免高采样率下仅取局部尾部样点漏算低频信号周期
    m_rangeCombo->setCurrentIndex(int(MeasureTableMode::View));
    m_rangeCombo->setMinimumWidth(92);
    m_rangeCombo->setToolTip(QStringLiteral(
        "选择测量表模式：\n"
        "• 最近样点 / 当前视窗 / 光标之间 / 全部样点：自动区间统计\n"
        "• 单光标读数：查看指定一条光标上所有通道的瞬时值\n"
        "• 双光标对比：查看两条光标上所有通道的值、ΔV 与平均斜率\n"
        "• 全部光标：横向矩阵展示所有已激活时间光标上的各通道值"));
    connect(m_rangeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int idx) {
        updateModeControlVisibility();
        if (!isCursorReadoutMode() && m_tableInReadoutLayout) {
            m_tableInReadoutLayout = false;
            rebuildColumns();
        }
        emit rangeIndexChanged(idx);
    });
    barLayout->addWidget(m_rangeCombo);

    const QString compactComboStyle = QStringLiteral(
        "QComboBox { combobox-popup: 0; background:#111B29; color:#EAF4FC; border:1px solid #2E4863;"
        " border-radius:3px; padding:1px 6px; font-size:11px; min-height:20px; }"
        "QComboBox:hover, QComboBox:focus { border-color:#39A5C8; }"
        "QComboBox QAbstractItemView { background:#0F1824; color:#EAF4FC; border:1px solid #2E4863;"
        " selection-background-color:#164E63; selection-color:#FFFFFF; outline:0; padding:2px 0px; }");

    auto onCursorPopupClosed = [this]() {
        if (!m_deferredCursorComboSync) return;
        QTimer::singleShot(0, this, [this]() {
            if (!m_deferredCursorComboSync) return;
            if (isComboPopupOpen(m_singleCursorCombo) ||
                isComboPopupOpen(m_cursorStartCombo) ||
                isComboPopupOpen(m_cursorEndCombo))
                return;
            m_deferredCursorComboSync = false;
            syncAvailableCursors(m_cachedCursors, m_cachedTimeLabels, m_cachedLastInteracted);
        });
    };

    auto setupCursorCombo = [&](StableCursorComboBox *combo, int minW, int popupMinW) {
        combo->setMinimumWidth(minW);
        combo->setMaxVisibleItems(12);
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setStyleSheet(compactComboStyle);
        combo->setOnPopupClosed(onCursorPopupClosed);
        if (QAbstractItemView *v = combo->view()) {
            v->setMinimumWidth(popupMinW);
            v->setTextElideMode(Qt::ElideNone);
        }
    };

    // 单光标选择器（仅“单光标读数”模式显示）
    auto *singleCombo = new StableCursorComboBox(bar);
    m_singleCursorCombo = singleCombo;
    m_singleCursorCombo->setObjectName(QStringLiteral("measureSingleCursorCombo"));
    setupCursorCombo(singleCombo, 152, 204);
    m_singleCursorCombo->setMaximumWidth(236);
    m_singleCursorCombo->setToolTip(QStringLiteral("选择要读取全通道值的垂直时间光标"));
    m_singleCursorCombo->hide();
    connect(m_singleCursorCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int idx) {
        if (m_syncing || idx < 0) return;
        const int code = m_singleCursorCombo->itemData(idx).toInt();
        if (code == 0) {
            m_followLastCursor = true;
            m_singleCursorRef = {};
        } else {
            m_followLastCursor = false;
            m_singleCursorRef = decodeCursorRef(code);
        }
        emit cursorSelectionChanged();
    });
    barLayout->addWidget(m_singleCursorCombo);

    // 双光标起止选择器（“光标之间”与“双光标对比”模式共用，支持同组与跨组组合）
    m_cursorPairBox = new QWidget(bar);
    m_cursorPairBox->setObjectName(QStringLiteral("measureCursorPairBox"));
    m_cursorPairBox->hide();
    auto *pairLay = new QHBoxLayout(m_cursorPairBox);
    pairLay->setContentsMargins(0, 0, 0, 0);
    pairLay->setSpacing(3);

    auto *startCombo = new StableCursorComboBox(m_cursorPairBox);
    m_cursorStartCombo = startCombo;
    m_cursorStartCombo->setObjectName(QStringLiteral("measureCursorStartCombo"));
    setupCursorCombo(startCombo, 98, 156);
    m_cursorStartCombo->setToolTip(QStringLiteral("选择起始时间光标（支持同组或跨组组合）"));

    auto *pairArrow = new QLabel(QStringLiteral("↔"), m_cursorPairBox);
    pairArrow->setStyleSheet(QStringLiteral("color:#5CC5ED; font-weight:bold; font-size:11px;"));

    auto *endCombo = new StableCursorComboBox(m_cursorPairBox);
    m_cursorEndCombo = endCombo;
    m_cursorEndCombo->setObjectName(QStringLiteral("measureCursorEndCombo"));
    setupCursorCombo(endCombo, 98, 156);
    m_cursorEndCombo->setToolTip(QStringLiteral("选择结束时间光标（支持同组或跨组组合）"));

    pairLay->addWidget(m_cursorStartCombo);
    pairLay->addWidget(pairArrow);
    pairLay->addWidget(m_cursorEndCombo);
    barLayout->addWidget(m_cursorPairBox);

    auto onPairComboChanged = [this](int) {
        if (m_syncing) return;
        const int c1 = m_cursorStartCombo->currentData().toInt();
        const int c2 = m_cursorEndCombo->currentData().toInt();
        m_pairStartRef = decodeCursorRef(c1);
        m_pairEndRef = decodeCursorRef(c2);
        emit cursorSelectionChanged();
    };
    connect(m_cursorStartCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, onPairComboChanged);
    connect(m_cursorEndCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, onPairComboChanged);

    m_cursorMetaLabel = new QLabel(bar);
    m_cursorMetaLabel->setObjectName(QStringLiteral("measureCursorMeta"));
    m_cursorMetaLabel->setStyleSheet(QStringLiteral(
        "color:#7DD3FC; background:#0D1927; border:1px solid #243C54; border-radius:2px;"
        " padding:1px 6px; font-family:\"Consolas\", monospace; font-size:11px;"));
    m_cursorMetaLabel->hide();
    barLayout->addWidget(m_cursorMetaLabel);

    m_metricBtn = new QToolButton(bar);
    m_metricBtn->setObjectName(QStringLiteral("measureMetricPicker"));
    m_metricBtn->setText(QStringLiteral("测量项 (6)"));
    m_metricBtn->setPopupMode(QToolButton::InstantPopup);
    m_metricBtn->setStyleSheet(QStringLiteral(
        "QToolButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:1px 14px 1px 6px; font-size:11px; min-height:20px; }"
        "QToolButton:hover { border-color:#39A5C8; color:#EAF6FC; }"));
    auto *menu = new QMenu(m_metricBtn);
    for (int i = 0; i < static_cast<int>(MeasureMetric::Count); ++i) {
        const auto m = static_cast<MeasureMetric>(i);
        QAction *act = menu->addAction(ScopeDsp::metricName(m));
        act->setCheckable(true);
        act->setData(i);
        m_metricActions.append(act);
        connect(act, &QAction::toggled, this, [this](bool) {
            if (m_syncing) return;
            QList<MeasureMetric> next;
            for (QAction *a : m_metricActions) {
                if (a->isChecked())
                    next.append(static_cast<MeasureMetric>(a->data().toInt()));
            }
            if (next.isEmpty()) next.append(MeasureMetric::Vpp);
            m_enabledMetrics = next;
            syncMetricMenuChecks();
            if (!isCursorReadoutMode()) rebuildColumns();
            emit metricsChanged();
        });
    }
    menu->addSeparator();
    menu->addAction(QStringLiteral("常用 6 项"), this, [this]() {
        setEnabledMetrics({MeasureMetric::Min, MeasureMetric::Max, MeasureMetric::Mean,
                           MeasureMetric::Vpp, MeasureMetric::Freq, MeasureMetric::Rms});
        emit metricsChanged();
    });
    menu->addAction(QStringLiteral("全选 14 项"), this, [this]() {
        QList<MeasureMetric> all;
        for (int i = 0; i < static_cast<int>(MeasureMetric::Count); ++i)
            all.append(static_cast<MeasureMetric>(i));
        setEnabledMetrics(all);
        emit metricsChanged();
    });
    m_metricBtn->setMenu(menu);
    barLayout->addWidget(m_metricBtn);

    const QString smallBtnStyle = QStringLiteral(
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:0 7px; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:disabled { color:#5A6C80; border-color:#222F40; background:#101722; }");

    m_statsCheck = new QCheckBox(QStringLiteral("统计"), bar);
    m_statsCheck->setObjectName(QStringLiteral("measureStatsCheck"));
    m_statsCheck->setToolTip(QStringLiteral("显示均值/最值/标准差等多轮统计"));
    m_resetStatsBtn = new QPushButton(QStringLiteral("清零"), bar);
    m_resetStatsBtn->setObjectName(QStringLiteral("measureStatsReset"));
    m_resetStatsBtn->setFixedHeight(22);
    m_resetStatsBtn->hide();
    m_resetStatsBtn->setStyleSheet(smallBtnStyle);
    barLayout->addWidget(m_statsCheck);
    barLayout->addWidget(m_resetStatsBtn);

    barLayout->addStretch(1);

    m_dualCheck = new QCheckBox(QStringLiteral("双通道延时/相位"), bar);
    m_dualCheck->setObjectName(QStringLiteral("measureDualCheck"));
    barLayout->addWidget(m_dualCheck);

    m_copyReadoutBtn = new QPushButton(QStringLiteral("复制"), bar);
    m_copyReadoutBtn->setObjectName(QStringLiteral("measureCopyReadoutBtn"));
    m_copyReadoutBtn->setFixedHeight(22);
    m_copyReadoutBtn->setStyleSheet(smallBtnStyle);
    m_copyReadoutBtn->setToolTip(QStringLiteral("复制当前光标全通道读数表到剪贴板"));
    m_copyReadoutBtn->hide();
    connect(m_copyReadoutBtn, &QPushButton::clicked, this, &MeasurePanel::copyCursorReadoutToClipboard);
    barLayout->addWidget(m_copyReadoutBtn);

    m_exportReadoutBtn = new QPushButton(QStringLiteral("导出 CSV..."), bar);
    m_exportReadoutBtn->setObjectName(QStringLiteral("measureExportReadoutBtn"));
    m_exportReadoutBtn->setFixedHeight(22);
    m_exportReadoutBtn->setStyleSheet(smallBtnStyle);
    m_exportReadoutBtn->setToolTip(QStringLiteral("将当前光标全通道读数导出为 CSV 表格"));
    m_exportReadoutBtn->hide();
    connect(m_exportReadoutBtn, &QPushButton::clicked, this, &MeasurePanel::onExportCursorReadoutClicked);
    barLayout->addWidget(m_exportReadoutBtn);

    barOuter->addLayout(barLayout);

    // 未开启时间光标 / 起止重合引导条
    m_cursorWarnBar = new QFrame(bar);
    m_cursorWarnBar->setObjectName(QStringLiteral("measureCursorWarnBar"));
    m_cursorWarnBar->setStyleSheet(QStringLiteral(
        "QFrame#measureCursorWarnBar { background:#231C10; border:1px solid #5B461D; border-radius:2px; }"));
    m_cursorWarnBar->hide();
    auto *warnLay = new QHBoxLayout(m_cursorWarnBar);
    warnLay->setContentsMargins(7, 3, 7, 3);
    warnLay->setSpacing(8);
    m_cursorWarnLabel = new QLabel(m_cursorWarnBar);
    m_cursorWarnLabel->setObjectName(QStringLiteral("measureCursorWarnLabel"));
    m_cursorWarnLabel->setStyleSheet(QStringLiteral("color:#FDE68A; font-size:11px; background:transparent;"));
    m_cursorWarnLabel->setWordWrap(true);
    warnLay->addWidget(m_cursorWarnLabel, 1);

    m_enableCursorBtn = new QPushButton(QStringLiteral("开启 X 光标"), m_cursorWarnBar);
    m_enableCursorBtn->setObjectName(QStringLiteral("measureEnableCursorBtn"));
    m_enableCursorBtn->setFixedHeight(21);
    m_enableCursorBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#1B455F; color:#EAF6FC; border:1px solid #39A5C8;"
        " border-radius:2px; padding:0 8px; font-size:11px; font-weight:bold; }"
        "QPushButton:hover { background:#225878; border-color:#63CCF0; }"));
    connect(m_enableCursorBtn, &QPushButton::clicked, this, &MeasurePanel::enableTimeCursorRequested);
    warnLay->addWidget(m_enableCursorBtn);
    barOuter->addWidget(m_cursorWarnBar);

    m_dualBox = new QWidget(bar);
    m_dualBox->setObjectName(QStringLiteral("measureDualBox"));
    m_dualBox->hide();
    auto *dualLayout = new QHBoxLayout(m_dualBox);
    dualLayout->setContentsMargins(0, 1, 0, 0);
    dualLayout->setSpacing(4);
    m_dualComboA = new QComboBox(m_dualBox);
    m_dualComboB = new QComboBox(m_dualBox);
    for (int ch = 0; ch < 32; ++ch) {
        m_dualComboA->addItem(QStringLiteral("CH%1").arg(ch));
        m_dualComboB->addItem(QStringLiteral("CH%1").arg(ch));
    }
    m_dualComboA->setCurrentIndex(0);
    m_dualComboB->setCurrentIndex(1);
    m_dualResultLabel = new QLabel(QStringLiteral("--"), m_dualBox);
    m_dualResultLabel->setObjectName(QStringLiteral("measureDualResult"));
    m_dualResultLabel->setMinimumWidth(0);
    m_dualResultLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_dualResultLabel->setStyleSheet(QStringLiteral("color:#79D6B2; font-weight:bold; font-size:11px;"));
    dualLayout->addWidget(m_dualComboA);
    dualLayout->addWidget(new QLabel(QStringLiteral("→"), m_dualBox));
    dualLayout->addWidget(m_dualComboB);
    dualLayout->addWidget(m_dualResultLabel, 1);
    barOuter->addWidget(m_dualBox);

    root->addWidget(bar);

    m_table = new QTableWidget(0, 7, this);
    m_table->setObjectName(QStringLiteral("measureTable"));
    m_table->horizontalHeader()->setMinimumSectionSize(70);
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_table->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_table->setMinimumHeight(76);
    m_table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_table->viewport()->installEventFilter(this);
    connect(m_table, &QTableWidget::cellClicked, this, [this](int row, int col) {
        if (m_tableInReadoutLayout || row < 0 || row >= m_rowChannels.size()) return;
        if (col < 1 || col > m_enabledMetrics.size()) return;
        const int ch = m_rowChannels.at(row);
        const MeasureMetric metric = m_enabledMetrics.at(col - 1);
        if (m_calloutCh == ch && m_calloutMetric == metric) {
            m_calloutCh = -1;
            emit metricCalloutRequested(ch, metric, false);
        } else {
            m_calloutCh = ch;
            m_calloutMetric = metric;
            emit metricCalloutRequested(ch, metric, true);
        }
        emit metricsChanged();
    });
    root->addWidget(m_table, 1);

    connect(m_statsCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_resetStatsBtn->setVisible(!isCursorReadoutMode() && on);
        emit statsToggled(on);
        emit metricsChanged();
    });
    connect(m_resetStatsBtn, &QPushButton::clicked, this, [this]() {
        resetStats();
        emit metricsChanged();
    });
    connect(m_dualCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_dualBox->setVisible(!isCursorReadoutMode() && m_dualSupported && on);
        if (!on) clearDualResult();
        emit dualConfigChanged();
    });
    connect(m_dualComboA, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MeasurePanel::dualConfigChanged);
    connect(m_dualComboB, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MeasurePanel::dualConfigChanged);

    syncMetricMenuChecks();
    updateModeControlVisibility();
    rebuildColumns();
}

int MeasurePanel::encodeCursorRef(const CursorRef &ref)
{
    return ref.isValid() ? (ref.groupId * 10 + ref.cursorId) : 0;
}

CursorRef MeasurePanel::decodeCursorRef(int code)
{
    if (code <= 0) return {};
    CursorRef r;
    r.groupId = code / 10;
    r.cursorId = code % 10;
    return r.isValid() ? r : CursorRef{};
}

MeasureTableMode MeasurePanel::tableMode() const
{
    const int idx = m_rangeCombo ? m_rangeCombo->currentIndex() : 0;
    if (idx < 0 || idx > int(MeasureTableMode::AllCursors))
        return MeasureTableMode::Recent;
    return static_cast<MeasureTableMode>(idx);
}

void MeasurePanel::setTableMode(MeasureTableMode mode)
{
    const int idx = qBound(0, int(mode), m_rangeCombo->count() - 1);
    if (m_rangeCombo->currentIndex() != idx) {
        m_rangeCombo->setCurrentIndex(idx);
    } else {
        updateModeControlVisibility();
    }
}

bool MeasurePanel::isCursorReadoutMode() const
{
    return int(tableMode()) >= int(MeasureTableMode::SingleCursor);
}

bool MeasurePanel::isCursorIntervalMode() const
{
    return tableMode() == MeasureTableMode::Cursors;
}

bool MeasurePanel::usesCursorPair() const
{
    const auto m = tableMode();
    return m == MeasureTableMode::Cursors || m == MeasureTableMode::CursorPairCompare;
}

void MeasurePanel::updateModeControlVisibility()
{
    const auto mode = tableMode();
    const bool readout = isCursorReadoutMode();
    const bool single = (mode == MeasureTableMode::SingleCursor);
    const bool pair = (mode == MeasureTableMode::Cursors || mode == MeasureTableMode::CursorPairCompare);
    const bool needsCursor = pair || readout;

    m_singleCursorCombo->setVisible(single);
    m_cursorPairBox->setVisible(pair);
    m_cursorMetaLabel->setVisible(needsCursor && !m_cursorMetaLabel->text().isEmpty());

    m_metricBtn->setVisible(!readout);
    m_statsCheck->setVisible(!readout);
    m_resetStatsBtn->setVisible(!readout && m_statsCheck->isChecked());
    m_dualCheck->setVisible(!readout && m_dualSupported);
    m_dualBox->setVisible(!readout && m_dualSupported && m_dualCheck->isChecked());

    m_copyReadoutBtn->setVisible(readout);
    m_exportReadoutBtn->setVisible(readout);

    if (!needsCursor)
        m_cursorWarnBar->hide();
}

void MeasurePanel::setCursorBinding(const CursorRef &singleRef, bool followLast,
                                    const CursorRef &startRef, const CursorRef &endRef)
{
    m_followLastCursor = followLast;
    m_singleCursorRef = followLast ? CursorRef{} : singleRef;
    m_pairStartRef = startRef;
    m_pairEndRef = endRef;
}

void MeasurePanel::syncAvailableCursors(const QVector<ActiveTimeCursorInfo> &cursors,
                                        const QStringList &timeLabels,
                                        const CursorRef &lastInteracted)
{
    const bool prevSync = m_syncing;
    m_syncing = true;

    auto findCursor = [&](const CursorRef &ref) -> int {
        if (!ref.isValid()) return -1;
        for (int i = 0; i < cursors.size(); ++i)
            if (cursors.at(i).ref == ref) return i;
        return -1;
    };

    // 1) 解析有效的单光标
    m_resolvedSingleRef = {};
    if (!cursors.isEmpty()) {
        if (!m_followLastCursor && findCursor(m_singleCursorRef) >= 0) {
            m_resolvedSingleRef = m_singleCursorRef;
        } else if (findCursor(lastInteracted) >= 0) {
            m_resolvedSingleRef = lastInteracted;
        } else {
            m_resolvedSingleRef = cursors.first().ref;
        }
    }

    // 2) 解析有效的起止光标对（保留用户显式选择含跨组；若无则默认活动组 A↔B）
    m_resolvedStartRef = {};
    m_resolvedEndRef = {};
    if (!cursors.isEmpty()) {
        int actA = -1, actB = -1;
        for (int i = 0; i < cursors.size(); ++i) {
            if (cursors.at(i).isActiveGroup) {
                if (cursors.at(i).ref.cursorId == 1 && actA < 0) actA = i;
                if (cursors.at(i).ref.cursorId == 2 && actB < 0) actB = i;
            }
        }
        if (actA < 0) actA = 0;
        if (actB < 0) actB = qMin(1, cursors.size() - 1);

        const int sIdx = findCursor(m_pairStartRef);
        const int eIdx = findCursor(m_pairEndRef);
        m_resolvedStartRef = (sIdx >= 0) ? cursors.at(sIdx).ref : cursors.at(actA).ref;
        m_resolvedEndRef = (eIdx >= 0) ? cursors.at(eIdx).ref : cursors.at(actB).ref;
    }

    m_cachedCursors = cursors;
    m_cachedTimeLabels = timeLabels;
    m_cachedLastInteracted = lastInteracted;

    bool anyDeferred = false;

    // 3) 刷新单光标下拉框（弹窗展开期间保持原位不清空、不跳动）
    {
        QVector<CursorComboEntry> singleEntries;
        singleEntries.reserve(cursors.size() + 1);
        QString followLabel = QStringLiteral("跟随拖动");
        const int lastIdx = findCursor(lastInteracted);
        if (lastIdx >= 0) {
            const QString tStr = (lastIdx < timeLabels.size()) ? timeLabels.at(lastIdx) : QString();
            followLabel = tStr.isEmpty()
                ? QStringLiteral("跟随拖动 (%1)").arg(cursors.at(lastIdx).shortLabel)
                : QStringLiteral("跟随拖动 (%1 · %2)").arg(cursors.at(lastIdx).shortLabel, tStr);
        }
        singleEntries.append({0, followLabel, QColor(), false});
        int selectedSingleRow = 0;
        for (int i = 0; i < cursors.size(); ++i) {
            const auto &c = cursors.at(i);
            const QString tStr = (i < timeLabels.size()) ? timeLabels.at(i) : QString();
            const QString itemTxt = tStr.isEmpty()
                ? c.shortLabel
                : QStringLiteral("%1 (%2)").arg(c.shortLabel, tStr);
            const int code = encodeCursorRef(c.ref);
            singleEntries.append({code, itemTxt, c.color, true});
            if (!m_followLastCursor && c.ref == m_resolvedSingleRef)
                selectedSingleRow = i + 1;
        }
        if (!syncCursorComboStable(m_singleCursorCombo, singleEntries, selectedSingleRow, !cursors.isEmpty()))
            anyDeferred = true;
    }

    // 4) 刷新起止光标对下拉框（同样避免清空导致下拉跳动）
    auto populatePairCombo = [&](QComboBox *combo, const CursorRef &selectedRef) {
        QVector<CursorComboEntry> pairEntries;
        if (cursors.isEmpty()) {
            pairEntries.append({0, QStringLiteral("无时间光标"), QColor(), false});
            if (!syncCursorComboStable(combo, pairEntries, 0, false))
                anyDeferred = true;
            return;
        }
        pairEntries.reserve(cursors.size());
        int selRow = 0;
        for (int i = 0; i < cursors.size(); ++i) {
            const auto &c = cursors.at(i);
            const QString tStr = (i < timeLabels.size()) ? timeLabels.at(i) : QString();
            const QString itemTxt = tStr.isEmpty()
                ? c.shortLabel
                : QStringLiteral("%1 (%2)").arg(c.shortLabel, tStr);
            pairEntries.append({encodeCursorRef(c.ref), itemTxt, c.color, true});
            if (c.ref == selectedRef) selRow = i;
        }
        if (!syncCursorComboStable(combo, pairEntries, selRow, true))
            anyDeferred = true;
    };
    populatePairCombo(m_cursorStartCombo, m_resolvedStartRef);
    populatePairCombo(m_cursorEndCombo, m_resolvedEndRef);

    m_deferredCursorComboSync = anyDeferred;
    m_syncing = prevSync;
    if (!anyDeferred)
        updateModeControlVisibility();
}

void MeasurePanel::setCursorIntervalMeta(const QString &metaText, const QString &warnText,
                                         bool showEnableButton)
{
    m_cursorMetaLabel->setText(metaText);
    const bool needsCursor = usesCursorPair() || isCursorReadoutMode();
    m_cursorMetaLabel->setVisible(needsCursor && !metaText.isEmpty());
    if (needsCursor && !warnText.isEmpty()) {
        m_cursorWarnLabel->setText(warnText);
        m_enableCursorBtn->setVisible(showEnableButton);
        m_cursorWarnBar->show();
    } else {
        m_cursorWarnBar->hide();
    }
}

void MeasurePanel::setEnabledMetrics(const QList<MeasureMetric> &metrics)
{
    m_enabledMetrics = metrics.isEmpty()
        ? QList<MeasureMetric>{MeasureMetric::Vpp} : metrics;
    syncMetricMenuChecks();
    if (!isCursorReadoutMode())
        rebuildColumns();
}

quint32 MeasurePanel::enabledMetricMask() const
{
    quint32 mask = 0;
    for (MeasureMetric m : m_enabledMetrics)
        mask |= (1u << int(m));
    return mask ? mask : (1u << int(MeasureMetric::Vpp));
}

void MeasurePanel::syncMetricMenuChecks()
{
    const bool prevSync = m_syncing;
    m_syncing = true;
    for (QAction *act : m_metricActions) {
        const auto m = static_cast<MeasureMetric>(act->data().toInt());
        act->setChecked(m_enabledMetrics.contains(m));
    }
    m_metricBtn->setText(QStringLiteral("测量项 (%1)").arg(m_enabledMetrics.size()));
    m_syncing = prevSync;
}

void MeasurePanel::rebuildColumns()
{
    QStringList headers{QStringLiteral("通道")};
    for (MeasureMetric m : m_enabledMetrics)
        headers << ScopeDsp::metricName(m);
    m_table->setColumnCount(headers.size());
    m_table->setHorizontalHeaderLabels(headers);
    updateColumnSizing();
}

void MeasurePanel::updateColumnSizing()
{
    if (!m_table || m_table->columnCount() <= 0) return;
    auto *hdr = m_table->horizontalHeader();
    hdr->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    const int dataCols = m_table->columnCount() - 1;
    if (dataCols <= 0) return;
    const int minColW = m_tableInReadoutLayout ? 102 : 78;
    const int availW = qMax(width() - 72, m_table->viewport()->width() - 60);
    const bool canStretch = (availW >= dataCols * minColW);
    hdr->setStretchLastSection(!canStretch);
    for (int col = 1; col <= dataCols; ++col) {
        hdr->setSectionResizeMode(col, canStretch ? QHeaderView::Stretch : QHeaderView::Interactive);
        if (!canStretch)
            m_table->setColumnWidth(col, minColW + 6);
    }
}

void MeasurePanel::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (m_scopeTag)
        m_scopeTag->setVisible(width() >= 420);
    updateColumnSizing();
}

void MeasurePanel::setStatsEnabled(bool on)
{
    const QSignalBlocker block(m_statsCheck);
    m_statsCheck->setChecked(on);
    m_resetStatsBtn->setVisible(!isCursorReadoutMode() && on);
}

void MeasurePanel::resetStats()
{
    m_stats.reset();
}

void MeasurePanel::setScopeTag(const QString &text, const QString &tip)
{
    if (m_scopeTag->text() != text) m_scopeTag->setText(text);
    if (m_table->toolTip() != tip) m_table->setToolTip(tip);
}

void MeasurePanel::beginRowCount(int rows)
{
    if (m_tableInReadoutLayout) {
        m_tableInReadoutLayout = false;
        rebuildColumns();
    }
    if (m_table->rowCount() != rows)
        m_table->setRowCount(rows);
    if (m_rowChannels.size() != rows) {
        m_rowChannels.resize(rows);
        m_rowUnits.resize(rows);
        m_rowPoints.resize(rows);
        m_rowCustomTips.resize(rows);
    }
}

bool MeasurePanel::eventFilter(QObject *watched, QEvent *event)
{
    if (m_table && watched == m_table->viewport() && event->type() == QEvent::ToolTip && !m_tableInReadoutLayout) {
        auto *he = static_cast<QHelpEvent *>(event);
        const QModelIndex idx = m_table->indexAt(he->pos());
        if (idx.isValid() && idx.row() >= 0 && idx.row() < m_rowChannels.size()) {
            const int row = idx.row();
            const int col = idx.column();
            if (col == 0) {
                const QString tip = m_rowCustomTips.at(row).isEmpty()
                    ? QStringLiteral("参与测量：%1 点").arg(m_rowPoints.at(row))
                    : m_rowCustomTips.at(row);
                QToolTip::showText(he->globalPos(), tip, m_table->viewport());
                return true;
            }
            if (col >= 1 && col <= m_enabledMetrics.size()) {
                const int ch = m_rowChannels.at(row);
                const QString &unit = m_rowUnits.at(row);
                const MeasureMetric metric = m_enabledMetrics.at(col - 1);
                QString tip = (m_calloutCh == ch && m_calloutMetric == metric)
                    ? QStringLiteral("◉ 已在波形画布标出该项测量辅助线（再次单击取消标注）")
                    : QStringLiteral("单击此单元格可在波形画布直观标出测量基准线");
                if (m_statsCheck->isChecked()) {
                    const MetricStats st = m_stats.stats(ch, metric);
                    if (st.count > 0) {
                        tip += QStringLiteral("\n\n轮数 %1\n均值 %2\n最小 %3\n最大 %4\n标准差 %5")
                            .arg(st.count)
                            .arg(ScopeDsp::formatMetricValue(metric, st.mean, true, unit))
                            .arg(ScopeDsp::formatMetricValue(metric, st.minimum, true, unit))
                            .arg(ScopeDsp::formatMetricValue(metric, st.maximum, true, unit))
                            .arg(ScopeDsp::formatMetricValue(metric, st.stdDev(), true, unit));
                    }
                }
                QToolTip::showText(he->globalPos(), tip, m_table->viewport());
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void MeasurePanel::updateRow(int row, int ch, const QString &label, const QColor &color,
                             const QString &unit, const ScopeMeasureResult &result,
                             bool recordStats, const QString &tip)
{
    if (row < 0 || row >= m_table->rowCount()) return;
    if (recordStats && result.valid)
        m_stats.record(ch, result);

    if (row < m_rowChannels.size()) {
        m_rowChannels[row] = ch;
        m_rowUnits[row] = unit;
        m_rowPoints[row] = result.points;
        m_rowCustomTips[row] = tip;
    }

    static const QFont kChBoldFont(QStringLiteral("Consolas"), 9, QFont::Bold);
    QTableWidgetItem *item0 = m_table->item(row, 0);
    if (!item0) {
        item0 = new QTableWidgetItem;
        item0->setFont(kChBoldFont);
        m_table->setItem(row, 0, item0);
    }
    if (item0->text() != label) item0->setText(label);
    if (item0->foreground().color() != color) item0->setForeground(color);

    const bool showStats = m_statsCheck->isChecked();
    for (int c = 0; c < m_enabledMetrics.size(); ++c) {
        const MeasureMetric metric = m_enabledMetrics.at(c);
        const int colIdx = c + 1;
        bool hasVal = false;
        const double v = result.metricValue(metric, &hasVal);
        QString text = ScopeDsp::formatMetricValue(metric, v, hasVal, unit);
        if (showStats) {
            const MetricStats st = m_stats.stats(ch, metric);
            if (st.count > 0) {
                text += QStringLiteral("\nμ:%1  σ:%2")
                    .arg(ScopeDsp::formatMetricValue(metric, st.mean, true, unit))
                    .arg(ScopeDsp::formatMetricValue(metric, st.stdDev(), true, unit));
            }
        }
        const bool isCalloutActive = (m_calloutCh == ch && m_calloutMetric == metric);
        if (isCalloutActive)
            text = QStringLiteral("◉ ") + text;
        QTableWidgetItem *it = m_table->item(row, colIdx);
        if (!it) {
            it = new QTableWidgetItem;
            m_table->setItem(row, colIdx, it);
        }
        if (it->text() != text) it->setText(text);
        if (isCalloutActive) {
            it->setForeground(QColor(0x7D, 0xD3, 0xFC));
            it->setBackground(QColor(0x10, 0x2A, 0x3D));
        } else {
            if (it->foreground().style() != Qt::NoBrush)
                it->setData(Qt::ForegroundRole, QVariant());
            if (it->background().style() != Qt::NoBrush)
                it->setData(Qt::BackgroundRole, QVariant());
        }
        const Qt::Alignment align = hasVal ? (Qt::AlignRight | Qt::AlignVCenter)
                                           : (Qt::AlignCenter);
        if (it->textAlignment() != int(align)) it->setTextAlignment(align);
    }
    const int targetH = showStats ? 38 : 24;
    if (m_table->rowHeight(row) != targetH)
        m_table->setRowHeight(row, targetH);
}

void MeasurePanel::updateCursorReadoutTable(const QVector<ActiveTimeCursorInfo> &shownCursors,
                                            const QStringList &cursorTimeLabels,
                                            const QVector<CursorReadoutRowInput> &rows,
                                            const QString &metaText,
                                            const QString &warnText,
                                            bool showEnableButton)
{
    m_tableInReadoutLayout = true;
    setCursorIntervalMeta(metaText, warnText, showEnableButton);

    const auto mode = tableMode();
    QStringList headers{QStringLiteral("通道")};
    QVector<QColor> headerColors{QColor()};

    if (mode == MeasureTableMode::SingleCursor) {
        const QString cName = shownCursors.isEmpty() ? QStringLiteral("光标") : shownCursors.first().shortLabel;
        headers << QStringLiteral("%1 瞬时值").arg(cName)
                << QStringLiteral("局部斜率 dV/dt")
                << QStringLiteral("相对 T0 偏移")
                << QStringLiteral("采样状态");
        headerColors << (shownCursors.isEmpty() ? QColor() : shownCursors.first().color)
                     << QColor() << QColor() << QColor();
    } else if (mode == MeasureTableMode::CursorPairCompare) {
        const QString cA = (shownCursors.size() >= 1) ? shownCursors.at(0).shortLabel : QStringLiteral("起点");
        const QString cB = (shownCursors.size() >= 2) ? shownCursors.at(1).shortLabel : QStringLiteral("终点");
        const QString tA = (cursorTimeLabels.size() >= 1) ? cursorTimeLabels.at(0) : QString();
        const QString tB = (cursorTimeLabels.size() >= 2) ? cursorTimeLabels.at(1) : QString();
        headers << (tA.isEmpty() ? QStringLiteral("%1 值").arg(cA) : QStringLiteral("%1 (%2)").arg(cA, tA))
                << (tB.isEmpty() ? QStringLiteral("%1 值").arg(cB) : QStringLiteral("%1 (%2)").arg(cB, tB))
                << QStringLiteral("ΔV (%1−%2)").arg(cB, cA)
                << QStringLiteral("平均斜率 ΔV/Δt");
        headerColors << (shownCursors.size() >= 1 ? shownCursors.at(0).color : QColor())
                     << (shownCursors.size() >= 2 ? shownCursors.at(1).color : QColor())
                     << QColor(QStringLiteral("#79D6B2"))
                     << QColor();
    } else {
        // AllCursors 矩阵
        if (shownCursors.isEmpty()) {
            headers << QStringLiteral("光标值");
            headerColors << QColor();
        } else {
            for (int i = 0; i < shownCursors.size(); ++i) {
                const QString tStr = (i < cursorTimeLabels.size()) ? cursorTimeLabels.at(i) : QString();
                headers << (tStr.isEmpty()
                                ? shownCursors.at(i).shortLabel
                                : QStringLiteral("%1 (%2)").arg(shownCursors.at(i).shortLabel, tStr));
                headerColors << shownCursors.at(i).color;
            }
        }
    }

    const bool prevUpdates = m_table->updatesEnabled();
    m_table->setUpdatesEnabled(false);

    const bool colChanged = (m_table->columnCount() != headers.size());
    if (colChanged)
        m_table->setColumnCount(headers.size());
    for (int col = 0; col < headers.size(); ++col) {
        QTableWidgetItem *hItem = m_table->horizontalHeaderItem(col);
        if (!hItem) {
            hItem = new QTableWidgetItem;
            m_table->setHorizontalHeaderItem(col, hItem);
        }
        if (hItem->text() != headers.at(col))
            hItem->setText(headers.at(col));
        if (col < headerColors.size() && headerColors.at(col).isValid()) {
            if (hItem->foreground().style() == Qt::NoBrush || hItem->foreground().color() != headerColors.at(col))
                hItem->setForeground(headerColors.at(col));
        } else if (hItem->foreground().style() != Qt::NoBrush) {
            hItem->setData(Qt::ForegroundRole, QVariant());
        }
    }
    if (colChanged)
        updateColumnSizing();

    if (m_table->rowCount() != rows.size())
        m_table->setRowCount(rows.size());

    m_lastReadoutMeta = metaText;
    m_lastReadoutHeaders = headers;
    m_lastReadoutRows.clear();
    m_lastReadoutRows.reserve(rows.size());

    static const QFont monoFont(QStringLiteral("Consolas"), 9);
    static const QFont monoBoldFont(QStringLiteral("Consolas"), 9, QFont::Bold);

    auto setCell = [&](int r, int c, const QString &text, Qt::Alignment align,
                       const QFont &font, const QColor &fg, const QString &tip) {
        QTableWidgetItem *it = m_table->item(r, c);
        if (!it) {
            it = new QTableWidgetItem;
            m_table->setItem(r, c, it);
        }
        if (it->text() != text) it->setText(text);
        if (it->textAlignment() != int(align)) it->setTextAlignment(align);
        if (it->font() != font) it->setFont(font);
        if (fg.isValid()) {
            if (it->foreground().style() == Qt::NoBrush || it->foreground().color() != fg)
                it->setForeground(fg);
        } else if (it->foreground().style() != Qt::NoBrush) {
            it->setData(Qt::ForegroundRole, QVariant());
        }
        if (it->toolTip() != tip) it->setToolTip(tip);
    };

    const double pairDtSec = (mode == MeasureTableMode::CursorPairCompare && shownCursors.size() >= 2)
        ? ((shownCursors.at(1).timeMs - shownCursors.at(0).timeMs) * 1e-3)
        : 0.0;

    for (int r = 0; r < rows.size(); ++r) {
        const auto &in = rows.at(r);
        setCell(r, 0, in.label, Qt::AlignLeft | Qt::AlignVCenter, monoBoldFont, in.color, in.label);

        QStringList csvRow{in.label};
        if (mode == MeasureTableMode::SingleCursor) {
            const CursorChannelSample s = in.samples.isEmpty() ? CursorChannelSample{} : in.samples.first();
            const QString valTxt = s.valid ? formatSignedSi(s.value, in.unit, 5) : QStringLiteral("--");
            const QString slopeTxt = (s.valid && s.hasSlope)
                ? formatSlopeSi(s.slopePerSec, in.unit, true) : QStringLiteral("--");
            const QString t0Txt = (s.valid && s.hasT0Delta)
                ? formatSignedSi(s.deltaFromT0, in.unit, 4) : QStringLiteral("--");
            const QString stateTxt = !s.valid
                ? (shownCursors.isEmpty() ? QStringLiteral("未开光标") : QStringLiteral("超出数据范围"))
                : (s.approximate ? QStringLiteral("概览均值") : QStringLiteral("精确样点"));
            const QString stateTip = s.approximate
                ? QStringLiteral("当前处于远景概览缩放，读数为所在降采样桶均值；放大波形后自动显示精确样点")
                : QString();

            setCell(r, 1, valTxt, s.valid ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoBoldFont, s.valid ? QColor(QStringLiteral("#F0FAFF")) : QColor(QStringLiteral("#7F98B2")),
                    stateTip);
            setCell(r, 2, slopeTxt, (s.valid && s.hasSlope) ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoFont, (s.valid && s.hasSlope)
                        ? (s.slopePerSec >= 0.0 ? QColor(QStringLiteral("#7DD3FC")) : QColor(QStringLiteral("#FCA5A5")))
                        : QColor(QStringLiteral("#7F98B2")),
                    QString());
            setCell(r, 3, t0Txt, (s.valid && s.hasT0Delta) ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoFont, QColor(QStringLiteral("#79D6B2")), QString());
            setCell(r, 4, stateTxt, Qt::AlignCenter, monoFont,
                    s.approximate ? QColor(QStringLiteral("#FDE68A")) : QColor(QStringLiteral("#8FA9C0")),
                    stateTip);

            csvRow << valTxt << slopeTxt << t0Txt << stateTxt;
        } else if (mode == MeasureTableMode::CursorPairCompare) {
            const CursorChannelSample sA = (in.samples.size() >= 1) ? in.samples.at(0) : CursorChannelSample{};
            const CursorChannelSample sB = (in.samples.size() >= 2) ? in.samples.at(1) : CursorChannelSample{};
            const QString valA = sA.valid ? formatSignedSi(sA.value, in.unit, 5) : QStringLiteral("--");
            const QString valB = sB.valid ? formatSignedSi(sB.value, in.unit, 5) : QStringLiteral("--");
            const bool bothValid = sA.valid && sB.valid;
            const double dv = bothValid ? (sB.value - sA.value) : std::numeric_limits<double>::quiet_NaN();
            const QString dvTxt = bothValid ? formatSignedSi(dv, in.unit, 5) : QStringLiteral("--");
            const bool hasAvgSlope = bothValid && std::fabs(pairDtSec) > 1e-12;
            const double avgSlope = hasAvgSlope ? (dv / pairDtSec) : std::numeric_limits<double>::quiet_NaN();
            const QString slopeTxt = hasAvgSlope ? formatSlopeSi(avgSlope, in.unit, true) : QStringLiteral("--");

            const QString approxTipA = sA.approximate ? QStringLiteral("概览桶均值，放大可查看精确样点") : QString();
            const QString approxTipB = sB.approximate ? QStringLiteral("概览桶均值，放大可查看精确样点") : QString();

            setCell(r, 1, valA, sA.valid ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoFont, sA.valid ? QColor(QStringLiteral("#EAF6FC")) : QColor(QStringLiteral("#7F98B2")), approxTipA);
            setCell(r, 2, valB, sB.valid ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoFont, sB.valid ? QColor(QStringLiteral("#EAF6FC")) : QColor(QStringLiteral("#7F98B2")), approxTipB);
            setCell(r, 3, dvTxt, bothValid ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoBoldFont, bothValid ? QColor(QStringLiteral("#79D6B2")) : QColor(QStringLiteral("#7F98B2")), QString());
            setCell(r, 4, slopeTxt, hasAvgSlope ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                    monoFont, hasAvgSlope
                        ? (avgSlope >= 0.0 ? QColor(QStringLiteral("#7DD3FC")) : QColor(QStringLiteral("#FCA5A5")))
                        : QColor(QStringLiteral("#7F98B2")), QString());

            csvRow << valA << valB << dvTxt << slopeTxt;
        } else {
            // AllCursors 矩阵
            if (shownCursors.isEmpty()) {
                setCell(r, 1, QStringLiteral("--"), Qt::AlignCenter, monoFont,
                        QColor(QStringLiteral("#7F98B2")), QString());
                csvRow << QStringLiteral("--");
            } else {
                for (int ci = 0; ci < shownCursors.size(); ++ci) {
                    const CursorChannelSample s = (ci < in.samples.size()) ? in.samples.at(ci) : CursorChannelSample{};
                    const QString valTxt = s.valid ? formatSignedSi(s.value, in.unit, 5) : QStringLiteral("--");
                    const QString tip = s.approximate ? QStringLiteral("概览桶均值，放大可查看精确样点") : QString();
                    setCell(r, ci + 1, valTxt, s.valid ? (Qt::AlignRight | Qt::AlignVCenter) : Qt::AlignCenter,
                            monoBoldFont,
                            s.valid ? QColor(QStringLiteral("#F0FAFF")) : QColor(QStringLiteral("#7F98B2")),
                            tip);
                    csvRow << valTxt;
                }
            }
        }
        m_lastReadoutRows.append(csvRow);
        if (m_table->rowHeight(r) != 24)
            m_table->setRowHeight(r, 24);
    }

    m_table->setUpdatesEnabled(prevUpdates);
    const bool hasExportData = !shownCursors.isEmpty() && !rows.isEmpty();
    m_copyReadoutBtn->setEnabled(hasExportData);
    m_exportReadoutBtn->setEnabled(hasExportData);
}

QString MeasurePanel::formatCursorReadoutText(bool csv) const
{
    QStringList lines;
    if (!m_lastReadoutMeta.isEmpty()) {
        lines << (csv ? (QStringLiteral("# ") + m_lastReadoutMeta) : m_lastReadoutMeta);
    }
    const QChar sep = csv ? QLatin1Char(',') : QLatin1Char('\t');
    auto joinRow = [&](const QStringList &cells) -> QString {
        if (!csv) return cells.join(sep);
        QStringList esc;
        esc.reserve(cells.size());
        for (const QString &c : cells) esc << csvEscapeCell(c);
        return esc.join(sep);
    };
    if (!m_lastReadoutHeaders.isEmpty())
        lines << joinRow(m_lastReadoutHeaders);
    for (const auto &row : m_lastReadoutRows)
        lines << joinRow(row);
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

bool MeasurePanel::exportCursorReadoutCsv(const QString &filePath, QString *errOut) const
{
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    QTextStream out(&file);
    out.setCodec("UTF-8");
    out.setGenerateByteOrderMark(true);
    out << formatCursorReadoutText(true);
    out.flush();
    if (!file.commit()) {
        if (errOut) *errOut = file.errorString();
        return false;
    }
    return true;
}

void MeasurePanel::copyCursorReadoutToClipboard()
{
    if (m_lastReadoutRows.isEmpty()) return;
    if (QClipboard *cb = QApplication::clipboard()) {
        cb->setText(formatCursorReadoutText(false));
        emit statusNotice(QStringLiteral("已复制当前光标全通道读数到剪贴板"));
    }
}

void MeasurePanel::onExportCursorReadoutClicked()
{
    if (m_lastReadoutRows.isEmpty()) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出光标读数表"),
        QStringLiteral("cursor_readout.csv"),
        QStringLiteral("CSV 表格 (*.csv)"));
    if (path.isEmpty()) return;
    QString err;
    if (!exportCursorReadoutCsv(path, &err)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"),
                             QStringLiteral("无法保存光标读数表：%1").arg(err));
        return;
    }
    emit statusNotice(QStringLiteral("已导出光标读数：%1").arg(path));
}

void MeasurePanel::updateDualResult(const QVector<double> &a, const QVector<double> &b, double sampleRate)
{
    if (!m_dualCheck->isChecked()) return;
    applyDualResult(ScopeDsp::measureDual(a, b, sampleRate));
}

void MeasurePanel::applyDualResult(const DualMeasureResult &res)
{
    if (!m_dualCheck->isChecked()) return;
    if (!res.valid) {
        clearDualResult();
        return;
    }
    const QString text = QStringLiteral("延时 %1 · 相位 %2°")
        .arg(ScopeDsp::formatSiValue(res.delaySec, QStringLiteral("s"), 4))
        .arg(res.phaseDeg, 0, 'f', 1);
    m_dualResultLabel->setText(text);
}

void MeasurePanel::clearDualResult()
{
    m_dualResultLabel->setText(QStringLiteral("--"));
}

void MeasurePanel::clearActiveCallout()
{
    m_calloutCh = -1;
}

void MeasurePanel::setDualSupported(bool supported)
{
    m_dualSupported = supported;
    const bool show = supported && !isCursorReadoutMode();
    if (m_dualCheck) m_dualCheck->setVisible(show);
    if (m_dualBox) m_dualBox->setVisible(show && m_dualCheck && m_dualCheck->isChecked());
    if (!supported) clearDualResult();
}
