#include "MainWindow.h"

#include "channel_inspector.h"
#include "channel_quick_popup.h"
#include "connection_settings_dialog.h"
#include "continuity_check_dialog.h"
#include "device_storage_controller.h"
#include "toast_notification.h"
#include "dock_title_bar.h"
#include "fft_panel.h"
#include "eye_diagram_dock.h"
#include "local_pcie_backend.h"
#include "measure_panel.h"
#include "parameterpanel.h"
#include "plotarea.h"
#include "protocol.h"
#include "protocol_decode_controller.h"
#include "protocol_dock_widget.h"
#include "protocol_error_monitor.h"
#include "protocol_panel.h"
#include "record_replay_dialog.h"
#include "replay_timeline_bar.h"
#include "scope_icons.h"
#include "scope_quick_bar.h"
#include "scope_theme.h"
#include "scope_thread_pools.h"
#include "unified_device_backend.h"
#include "voltageconverter.h"
#include "waveformwidget.h"
#include "workspace_preset_io.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLayout>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QUrl>
#include <QResizeEvent>
#include <QScreen>
#include <QSettings>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStatusBar>
#include <QToolButton>
#include <QThread>
#include <QWindow>
#include <QtConcurrentRun>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <thread>
#include <vector>

namespace {
constexpr int kPointsPerUnit = FRAME_CAPTURE_UNIT_POINTS;
constexpr int kHorizontalDivisions = 10;
constexpr int kRepeatIntervalMs = 33;
constexpr double kRollThresholdMsPerDiv = 100.0;
constexpr double kSampleRates[] = {1000000, 500000, 250000, 100000, 50000, 25000, 10000, 5000};
constexpr int kDockStateVersion = 5;

int captureUnits(double durationMs, double unitMs, int maximum)
{
    const double units = qBound(1.0, durationMs / unitMs, double(maximum));
    const int nearest = qRound(units);
    return qFuzzyCompare(units, double(nearest)) ? nearest : int(std::ceil(units));
}

int captureOffsetUnits(double offsetMs, double unitMs, int length, int maxPretriggerUnits)
{
    return qBound(qMax(1 - length, -maxPretriggerUnits),
                  qRound(offsetMs / unitMs), length);
}

double niceDecimalStep(double roughStep, double minStep, double maxStep)
{
    if (!(roughStep > 0.0) || !std::isfinite(roughStep))
        return minStep;
    const double clamped = qBound(minStep, roughStep, maxStep);
    const double exp10 = std::pow(10.0, std::floor(std::log10(clamped)));
    const double norm = clamped / exp10;
    double mult = 1.0;
    if (norm < 1.5) mult = 1.0;
    else if (norm < 3.5) mult = 2.0;
    else if (norm < 7.5) mult = 5.0;
    else mult = 10.0;
    return qBound(minStep, mult * exp10, maxStep);
}

bool isSpinBeingEdited(const QDoubleSpinBox *spin)
{
    if (!spin) return false;
    if (spin->hasFocus()) return true;
    const QLineEdit *le = spin->findChild<QLineEdit *>();
    return le && le->hasFocus();
}

void computeScopeCapturePlan(double timeScaleMs, double hPosMs, double unitMs, int maxUnits,
                             int maxPretriggerUnits, int minDepthUnits,
                             int &outLength, int &outOffset, bool &outClamped)
{
    const int maxMu = qMax(1, maxUnits);
    const double spanMs = 10.0 * timeScaleMs;
    const int minDepth = (minDepthUnits > 0) ? qBound(1, minDepthUnits, maxMu) : 1;
    const int maxPre = qMin(maxMu - 1, qMax(0, maxPretriggerUnits));
    if (std::fabs(hPosMs) < 1e-6) {
        const int spanHalf = captureUnits(0.5 * spanMs, unitMs, qMax(1, maxMu / 2));
        const int depthHalf = (minDepth + 1) / 2;
        const int halfUnits = qBound(1, qMax(spanHalf, depthHalf),
                                     qMax(1, qMin(maxMu / 2, maxPre)));
        outLength = qBound(maxMu >= 2 ? 2 : 1, qMax(halfUnits * 2, minDepth), maxMu);
        outOffset = -qMin(outLength - 1, halfUnits);
        outClamped = (spanMs > double(outLength) * unitMs + 1e-9);
        return;
    }

    const double wantStart = hPosMs - 0.5 * spanMs;
    const double wantEnd = hPosMs + 0.5 * spanMs;
    const bool t0InView = (wantStart <= 1e-9 && wantEnd >= -1e-9);

    // 触发点 T0 在当前屏内但屏幕跨度超出上限（如 16M 固定深度或 64M 板卡满深）时，
    // 必须将采集窗锚定在 T0 处并按屏内 T0 的左右比例分配预触发/后触发，
    // 避免以远离 T0 的屏幕中心 hPosMs 对齐导致波形脱离触发点悬空。
    if (t0InView) {
        const double maxSpanMs = double(maxMu) * unitMs;
        if (spanMs > maxSpanMs + 1e-9) {
            const int length = maxMu;
            const double preFrac = qBound(0.0, (-wantStart) / qMax(1e-9, spanMs), 1.0);
            int preUnits = qRound(double(length) * preFrac);
            if (wantStart < -1e-9 && length >= 2 && preUnits < 1) preUnits = 1;
            if (wantEnd > 1e-9 && length >= 2 && preUnits >= length) preUnits = length - 1;
            preUnits = qBound(0, preUnits, qMin(length - 1, maxPre));
            outLength = length;
            outOffset = -preUnits;
            outClamped = true;
            return;
        }
    }

    int startUnit = qMax(-maxPre, int(std::floor(wantStart / unitMs + 1e-9)));
    int endUnit = qMax(qMax(1, startUnit + 1), int(std::ceil(wantEnd / unitMs - 1e-9)));
    // T0 保留防线：轻度向右推离 T0 且余量足够时，至少保留 T0 在窗口内 1K 处避免轻易滑出
    if (startUnit > 0 && wantStart <= 1.5 * spanMs && endUnit + 1 <= maxMu) {
        startUnit = -1;
    }
    int length = endUnit - startUnit;
    if (length < minDepth) {
        const int extra = minDepth - length;
        const int wantPre = qMax(0, -startUnit);
        const int wantPost = qMax(0, endUnit);
        int addPre = 0;
        if (startUnit <= 0 && wantPre + wantPost > 0) {
            const double preFraction = qBound(0.05, double(wantPre) / double(wantPre + wantPost), 0.95);
            addPre = qRound(double(extra) * preFraction);
        }
        const int newStart = qMax(-maxPre, startUnit - addPre);
        const int usedPre = startUnit - newStart;
        const int newEnd = qMin(maxMu, endUnit + (extra - usedPre));
        startUnit = newStart;
        endUnit = newEnd;
        length = endUnit - startUnit;
        if (length < minDepth) {
            const int stillNeed = minDepth - length;
            startUnit = qMax(-maxPre, startUnit - stillNeed);
            length = endUnit - startUnit;
            if (length < minDepth) {
                endUnit = startUnit + minDepth;
                length = minDepth;
            }
        }
    }
    if (length > maxMu) {
        length = maxMu;
        if (t0InView) {
            const double preFrac = qBound(0.0, (-wantStart) / qMax(1e-9, spanMs), 1.0);
            int preUnits = qRound(double(length) * preFrac);
            if (wantStart < -1e-9 && length >= 2 && preUnits < 1) preUnits = 1;
            if (wantEnd > 1e-9 && length >= 2 && preUnits >= length) preUnits = length - 1;
            startUnit = -qBound(0, preUnits, qMin(length - 1, maxPre));
        } else {
            startUnit = qBound(qMax(1 - length, -maxPre),
                               int(std::floor((hPosMs - 0.5 * double(length) * unitMs) / unitMs)),
                               length);
        }
    } else if (startUnit > length) {
        length = qMin(maxMu, startUnit);
        startUnit = qMin(startUnit, length);
    }
    outLength = qBound(1, length, maxMu);
    outOffset = qBound(qMax(1 - outLength, -maxPre),
                       startUnit, outLength);
    outClamped = (double(outOffset) * unitMs > wantStart + 1e-6) ||
                 (double(outOffset + outLength) * unitMs < wantEnd - 1e-6);
}
} // namespace

void MainWindow::sendTimeProbe(bool apply)
{
    time_sync_req_t request{};
    m_applyingOffset = apply;
    request.apply_offset = apply;
    if (apply) {
        request.apply_offset_ns = m_bestOffset;
        request.est_rtt_ns = quint32(qMin<qint64>(m_bestRtt, UINT32_MAX));
    }
    request.client_send_epoch_ns = m_probeStamp = ScopeDeviceBackend::currentUtcEpochNs();
    m_comm->sendSyncTime(request);
}

void MainWindow::triggerTimeSyncNow()
{
    if (!m_comm->isConnected() || !m_comm->supportsTimeSync()) return;
    m_needCurrentOffset = false;
    m_probeCount = 0;
    m_bestRtt = -1;
    sendTimeProbe(false);
}

void MainWindow::setDisplayTimeZone(const QString &tzId)
{
    applyDisplayTimeZone(tzId, true, false);
}

void MainWindow::populateTimeZoneMenu(QMenu *menu)
{
    if (!menu) return;
    menu->clear();
    if (!m_timeZoneActionGroup) {
        m_timeZoneActionGroup = new QActionGroup(this);
        m_timeZoneActionGroup->setExclusive(true);
    }

    static const QSet<QString> kCommonIds = {
        QStringLiteral("LOCAL"),
        QStringLiteral("UTC"),
        QStringLiteral("UTC+08:00"),
        QStringLiteral("UTC+09:00"),
        QStringLiteral("UTC+07:00"),
        QStringLiteral("UTC+05:30"),
        QStringLiteral("UTC+01:00"),
        QStringLiteral("UTC-05:00"),
        QStringLiteral("UTC-08:00")
    };

    const auto &presets = displayTimeZonePresets();
    const QString curId = displayTimeZoneSettingId();
    auto addTzAction = [this, &curId](QMenu *target, const DisplayTimeZonePreset &p) {
        const QString id = QString::fromLatin1(p.id);
        QString text = QString::fromUtf8(p.menuLabel);
        if (p.offsetMinutes == kDisplayTimeZoneSystemLocal) {
            const int prev = displayTimeZoneSettingMinutes();
            setDisplayTimeZoneSettingMinutes(kDisplayTimeZoneSystemLocal);
            const QString localShort = displayTimeZoneShortLabel();
            setDisplayTimeZoneSettingMinutes(prev);
            text = QStringLiteral("跟随系统时区 (%1)").arg(localShort);
        }
        QAction *act = target->addAction(text);
        act->setCheckable(true);
        act->setData(id);
        m_timeZoneActionGroup->addAction(act);
        if (id == curId) act->setChecked(true);
        connect(act, &QAction::triggered, this, [this, id]() {
            applyDisplayTimeZone(id, true, true);
        });
    };

    for (const auto &p : presets) {
        const QString id = QString::fromLatin1(p.id);
        if (kCommonIds.contains(id)) {
            addTzAction(menu, p);
            if (id == QLatin1String("UTC")) menu->addSeparator();
        }
    }
    menu->addSeparator();
    QMenu *moreMenu = menu->addMenu(QStringLiteral("更多时区 (UTC-12 ~ UTC+14)"));
    for (const auto &p : presets) {
        const QString id = QString::fromLatin1(p.id);
        if (!kCommonIds.contains(id))
            addTzAction(moreMenu, p);
    }
}

void MainWindow::refreshTimeSyncLabelFromCache()
{
    if (!m_timeSyncLabel || !m_hasLastTimeStatus) return;
    const time_status_t &s = m_lastTimeStatus;
    const bool hw = s.ptp_locked &&
        (s.time_source == FRAME_TIME_SOURCE_PTP_HW || s.time_source == FRAME_TIME_SOURCE_PPS_HW);
    const bool pc = s.time_source == FRAME_TIME_SOURCE_PC_SYNC;
    QString label = hw
        ? (s.time_source == FRAME_TIME_SOURCE_PPS_HW ? QStringLiteral("PPS 锁定") : QStringLiteral("1588 锁定"))
        : pc ? QStringLiteral("上位机对时") : QStringLiteral("未同步(本地RTC)");
    if (hw || pc) label += QStringLiteral(" ±") + formatUncertaintyNs(s.sync_uncertainty_ns);
    m_timeSyncLabel->setText(label);

    const QString badgeCss = hw
        ? QStringLiteral("color:#9AF2BC; background:#194932; border:1px solid #2A6E4D;")
        : pc
            ? QStringLiteral("color:#FFDB82; background:#4A3612; border:1px solid #7C5C20;")
            : QStringLiteral("color:#CED4DB; background:#343D46; border:1px solid #4E5B69;");
    const QString accentColor = hw ? QStringLiteral("#7BE6A5")
        : pc ? QStringLiteral("#FFDA7B") : QStringLiteral("#B5C4D4");
    m_timeSyncLabel->setStyleSheet(QStringLiteral(
        "QLabel#timeSyncStatusLabel { padding: 2px 6px; border-radius: 3px; %1 }"
        "QToolTip { background:#101824; color:#DCE7F3; border:1px solid #35506B; padding:6px 8px; }")
        .arg(badgeCss));

    auto formatSignedNs = [](qint64 ns) -> QString {
        const double absNs = std::fabs(double(ns));
        const QString sign = ns > 0 ? QStringLiteral("+") : (ns < 0 ? QStringLiteral("-") : QString());
        if (absNs < 1000.0)
            return QStringLiteral("%1%2 ns").arg(sign).arg(qAbs(ns));
        if (absNs < 1e6)
            return QStringLiteral("%1%2 µs").arg(sign).arg(absNs / 1e3, 0, 'f', absNs < 1e4 ? 2 : 1);
        if (absNs < 1e9)
            return QStringLiteral("%1%2 ms").arg(sign).arg(absNs / 1e6, 0, 'f', absNs < 1e7 ? 3 : 2);
        return QStringLiteral("%1%2 s").arg(sign).arg(absNs / 1e9, 0, 'f', 3);
    };
    auto formatPrettyIso = [](const QString &iso) -> QString {
        // 2026-12-03T12:36:24.374770917+08:00 -> 2026-12-03 12:36:24.374 771
        QString out = iso;
        const int tIdx = out.indexOf(QLatin1Char('T'));
        if (tIdx > 0) out[tIdx] = QLatin1Char(' ');
        // Strip trailing Z or +/-HH:MM zone suffix (zone is already shown in the label column)
        if (out.endsWith(QLatin1Char('Z'))) {
            out.chop(1);
        } else {
            const int plusPos = out.lastIndexOf(QLatin1Char('+'));
            const int minusPos = out.lastIndexOf(QLatin1Char('-'));
            const int tzPos = qMax(plusPos, minusPos);
            if (tzPos > 18) out = out.left(tzPos);
        }
        const int dotPos = out.indexOf(QLatin1Char('.'));
        if (dotPos > 0) {
            QString frac = out.mid(dotPos + 1);
            if (frac.size() >= 6) {
                out = out.left(dotPos + 1) + frac.left(3) + QLatin1Char(' ') + frac.mid(3, 3);
            }
        }
        return out;
    };

    const QString sourceDesc = hw
        ? (s.time_source == FRAME_TIME_SOURCE_PPS_HW ? QStringLiteral("PPS 硬件锁定") : QStringLiteral("PTP 1588 硬件锁定"))
        : pc ? QStringLiteral("上位机网络对时") : QStringLiteral("本地 RTC（未同步）");

    const int effOffMin = effectiveDisplayTimeZoneOffsetMinutes(s.server_epoch_ns);
    const QString tzShort = displayTimeZoneShortLabel(s.server_epoch_ns);
    const QString dispTime = formatPrettyIso(formatDisplayEpochNsIso(s.server_epoch_ns));
    const QString utcTime = formatPrettyIso(formatUtcEpochNsIso(s.server_epoch_ns));

    const QString kStyle = QStringLiteral("color:#8AA2BA; padding:2px 10px 2px 0; white-space:nowrap;");
    const QString vStyle = QStringLiteral("color:#EBF4FF; font-family:'Consolas','Microsoft YaHei UI',monospace; padding:2px 0; white-space:nowrap;");
    const QString vMuted = QStringLiteral("color:#B0C4D8; font-family:'Consolas','Microsoft YaHei UI',monospace; padding:2px 0; white-space:nowrap;");

    QString rows;
    rows += QStringLiteral("<tr><td style=\"%1\">时间源</td><td style=\"%2 color:%3; font-weight:bold;\">%4</td></tr>")
        .arg(kStyle, vStyle, accentColor, sourceDesc.toHtmlEscaped());
    if (effOffMin != 0) {
        rows += QStringLiteral("<tr><td style=\"%1\">设备时间 (%2)</td><td style=\"%3\">%4</td></tr>")
            .arg(kStyle, tzShort.toHtmlEscaped(), vStyle, dispTime.toHtmlEscaped());
        rows += QStringLiteral("<tr><td style=\"%1\">UTC 标准时间</td><td style=\"%2\">%3</td></tr>")
            .arg(kStyle, vMuted, utcTime.toHtmlEscaped());
    } else {
        rows += QStringLiteral("<tr><td style=\"%1\">设备时间 (UTC)</td><td style=\"%2\">%3</td></tr>")
            .arg(kStyle, vStyle, utcTime.toHtmlEscaped());
    }
    rows += QStringLiteral("<tr><td style=\"%1\">时钟偏差</td><td style=\"%2\">%3</td></tr>")
        .arg(kStyle, vStyle, formatSignedNs(s.ptp_offset_ns).toHtmlEscaped());
    rows += QStringLiteral("<tr><td style=\"%1\">估算精度</td><td style=\"%2\">±%3</td></tr>")
        .arg(kStyle, vStyle, formatUncertaintyNs(s.sync_uncertainty_ns).toHtmlEscaped());
    rows += QStringLiteral("<tr><td style=\"%1\">TAI − UTC</td><td style=\"%2\">%3 s</td></tr>")
        .arg(kStyle, vMuted).arg(s.tai_minus_utc_s);

    const QString html = QStringLiteral(
        "<div style=\"min-width:255px;\">"
        "<div style=\"font-weight:bold; color:#7ECBE8; padding-bottom:4px; margin-bottom:4px;"
        " border-bottom:1px solid #2A3F57;\">时间同步详情</div>"
        "<table cellspacing=\"0\" cellpadding=\"0\">%1</table>"
        "<div style=\"color:#6E869E; font-size:11px; padding-top:5px; margin-top:4px;"
        " border-top:1px solid #1E2F42;\">可在「网络 → 立即对时」手动重新校时</div>"
        "</div>").arg(rows);
    m_timeSyncLabel->setToolTip(html);
}

void MainWindow::applyDisplayTimeZone(const QString &tzId, bool persist, bool announce)
{
    if (!setDisplayTimeZoneById(tzId)) {
        setDisplayTimeZoneSettingMinutes(kDisplayTimeZoneSystemLocal);
    }
    const QString activeId = displayTimeZoneSettingId();
    const QString shortLabel = displayTimeZoneShortLabel();
    const bool isLocal = (displayTimeZoneSettingMinutes() == kDisplayTimeZoneSystemLocal);

    if (m_timeZoneBtn) {
        m_timeZoneBtn->setText(QStringLiteral("时区: %1").arg(shortLabel));
        m_timeZoneBtn->setToolTip(QStringLiteral(
            "当前显示时区：%1\n"
            "作用于波形绝对时标、光标读数、回放时间轴、设备记录列表、触发轮次与协议解码时刻列。\n"
            "底层设备存储、对时协议与 TDMS/CSV 导出仍保持标准 UTC/TAI。\n"
            "点击切换显示时区")
            .arg(isLocal ? QStringLiteral("跟随系统 (%1)").arg(shortLabel) : shortLabel));
    }
    if (m_timeZoneActionGroup) {
        for (QAction *act : m_timeZoneActionGroup->actions()) {
            const bool match = (act->data().toString() == activeId);
            if (match && !act->isChecked()) {
                const QSignalBlocker blk(act);
                act->setChecked(true);
            }
        }
    }
    if (persist) {
        QSettings().setValue(QStringLiteral("display/timeZone"), activeId);
    }

    refreshTimeSyncLabelFromCache();
    if (m_plotArea) {
        for (WaveformWidget *plot : m_plotArea->widgets())
            if (plot) plot->update();
    }
    if (m_replayPlotArea) {
        for (WaveformWidget *plot : m_replayPlotArea->widgets())
            if (plot) plot->update();
    }
    if (m_replayTimelineBar) m_replayTimelineBar->refreshDisplayTimeZone();
    if (m_recordPanel) m_recordPanel->refreshDisplayTimeZone();
    if (m_protocolPanel) m_protocolPanel->refreshDisplayTimeZone();
    if (m_replayProtocolPanel) m_replayProtocolPanel->refreshDisplayTimeZone();
    if (m_continuityDialog) m_continuityDialog->refreshDisplayTimeZone();
    if (isCursorDrivenMeasureMode()) updateMeasurements();
    if (m_storageController)
        updateStorageUi();

    if (announce && statusBar()) {
        statusBar()->showMessage(
            QStringLiteral("显示时区已切换为 %1（仅影响界面时间显示，存储记录仍保持标准 UTC/TAI）")
                .arg(isLocal ? QStringLiteral("跟随系统 (%1)").arg(shortLabel) : shortLabel), 3500);
    }
}

static void ensureScopeUiResourcesLoaded()
{
    Q_INIT_RESOURCE(ui_assets);
}

void MainWindow::applyIndustrialTheme(QApplication &app)
{
    ensureScopeUiResourcesLoaded();
    ScopeTheme::applyIndustrialTheme(app);
}

QList<int> MainWindow::displayedChannelsForPlot(const WaveformModel *model, const WaveformWidget *plot)
{
    QList<int> channels;
    if (!model || !plot) return channels;
    for (int ch : model->enabledChannels())
        if (plot->channelMask() & (1u << ch)) channels.append(ch);
    return channels;
}

double MainWindow::sampleRateForIndex(int index)
{
    return (index >= 0 && index < 8) ? kSampleRates[index] : 0.0;
}

double MainWindow::selectedSampleRateHz() const
{
    if (!m_sampleRateCombo || m_sampleRateCombo->currentIndex() < 0)
        return 0.0;
    const QVariant data = m_sampleRateCombo->currentData(Qt::UserRole);
    if (data.isValid()) {
        const double hz = data.toDouble();
        if (hz > 0.0) return hz;
    }
    return sampleRateForIndex(m_sampleRateCombo->currentIndex());
}

uint8_t MainWindow::rangeVppToCode(double vpp) const
{
    if (m_hasBoardCaps && m_boardCaps.range_count > 0) {
        const int count = qMin<int>(m_boardCaps.range_count, int(FRAME_MAX_BOARD_RANGES));
        uint8_t best = m_boardCaps.ranges[0].range_code;
        double bestErr = 1e18;
        for (int i = 0; i < count; ++i) {
            const double nom = double(m_boardCaps.ranges[i].nominal_uv) / 1e6;
            const double e = std::fabs(nom - vpp);
            if (e < bestErr) {
                bestErr = e;
                best = m_boardCaps.ranges[i].range_code;
            }
        }
        return best;
    }
    uint8_t best = 5;
    double bestErr = 1e9;
    for (uint8_t code = 1; code <= 12; ++code) {
        const double nom = VoltageConverter::nominalRangeForCode(code);
        if (nom <= 0.0) continue;
        const double e = std::fabs(nom - vpp);
        if (e < bestErr) { bestErr = e; best = code; }
    }
    return best;
}

void MainWindow::populateSampleRateComboFromCaps(const board_caps_t &caps)
{
    if (!m_sampleRateCombo || caps.rate_count == 0) return;
    const double prevHz = selectedSampleRateHz();
    const QSignalBlocker block(m_sampleRateCombo);
    m_sampleRateCombo->clear();
    const int n = qMin<int>(caps.rate_count, int(FRAME_MAX_BOARD_RATES));
    int matchIdx = -1;
    for (int i = 0; i < n; ++i) {
        const double hz = double(caps.rates_hz[i]);
        if (hz <= 0.0) continue;
        QString label;
        if (hz >= 1e6) label = QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'g', 6);
        else if (hz >= 1e3) label = QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'g', 6);
        else label = QStringLiteral("%1 Hz").arg(hz, 0, 'g', 6);
        const int idx = m_sampleRateCombo->count();
        m_sampleRateCombo->addItem(label, hz);
        if (matchIdx < 0 && prevHz > 0.0 && std::fabs(hz - prevHz) < 0.5)
            matchIdx = idx;
    }
    if (m_sampleRateCombo->count() > 0)
        m_sampleRateCombo->setCurrentIndex(matchIdx >= 0 ? matchIdx : 0);
}

void MainWindow::resetSampleRateComboToDefault()
{
    if (!m_sampleRateCombo) return;
    const double prevHz = selectedSampleRateHz();
    const QSignalBlocker block(m_sampleRateCombo);
    m_sampleRateCombo->clear();
    int matchIdx = -1;
    for (int i = 0; i < 8; ++i) {
        const double hz = kSampleRates[i];
        const QString label = (hz >= 1e6)
            ? QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'g', 6)
            : QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'g', 6);
        m_sampleRateCombo->addItem(label, hz);
        if (matchIdx < 0 && prevHz > 0.0 && std::fabs(hz - prevHz) < 0.5)
            matchIdx = i;
    }
    m_sampleRateCombo->setCurrentIndex(matchIdx >= 0 ? matchIdx : 0);
}

void MainWindow::populateMemDepthComboForMaxUnits(quint32 maxUnits)
{
    if (!m_memDepthCombo) return;
    const int prevVal = m_memDepthCombo->currentData().toInt();
    const QSignalBlocker block(m_memDepthCombo);
    m_memDepthCombo->clear();

    struct DepthEntry { const char *label; int units; };
    static const DepthEntry kBaseDepths[] = {
        {"自动", 0}, {"流畅自动 (≤2M)", -2048},
        {"64K", 64}, {"256K", 256}, {"512K", 512},
        {"1M", 1024}, {"2M", 2048}, {"4M", 4096}, {"8M", 8192}, {"16M", 16384}
    };
    for (const auto &entry : kBaseDepths)
        m_memDepthCombo->addItem(QString::fromUtf8(entry.label), entry.units);

    QString maxLabel = QStringLiteral("16M");
    if (maxUnits >= 32768u) {
        m_memDepthCombo->addItem(QStringLiteral("32M"), 32768);
        maxLabel = QStringLiteral("32M");
    } else if (maxUnits > 16384u) {
        m_memDepthCombo->addItem(QStringLiteral("32M"), int(maxUnits));
        maxLabel = QStringLiteral("32M");
    }
    if (maxUnits >= 65532u) {
        // WD7104 板载每通道 64M 点，SDK 读出严格要求 < 64M，故满深为 65532 K（64M - 4K）
        const int cap64 = int(qMin<quint32>(maxUnits, 65536u));
        m_memDepthCombo->addItem(QStringLiteral("64M"), cap64);
        maxLabel = QStringLiteral("64M");
    }

    m_memDepthCombo->setToolTip(QStringLiteral(
        "自动：按水平时基自动决定采样点数（最高 %1）；\n"
        "流畅自动 (≤2M)：连续示波刷新上限 2M 点/路以保持高帧率，点「单次」仍按满深度抓全量细节；\n"
        "固定深度（64K~%1）：严格锁定每轮采样点数为该深度（上下限一致），超限时自动锚定在触发点 T0。").arg(maxLabel));

    int idx = m_memDepthCombo->findData(prevVal);
    if (idx < 0 && prevVal > 0) {
        // Previous fixed depth exceeds current board capability -> clamp to largest available fixed depth
        idx = m_memDepthCombo->count() - 1;
    }
    m_memDepthCombo->setCurrentIndex(idx >= 0 ? idx : 0);
}

void MainWindow::resetMemDepthComboToDefault()
{
    populateMemDepthComboForMaxUnits(FRAME_CAPTURE_MAX_UNITS);
}

void MainWindow::resetBoardCapsToDefault()
{
    const bool hadCaps = m_hasBoardCaps;
    m_hasBoardCaps = false;
    m_boardCaps = {};
    m_boardSwitchPending = false;
    m_boardSwitchSeq = 0;
    m_hydrateFromDevicePending = false;
    m_hydrateAfterSwitch = false;
    m_remoteRunning = false;
    m_remoteStandaloneActive = false;
    m_remoteRecordId = 0;
    m_remoteDefaultBoardId = 0;
    m_activeCfgPollTimer.stop();
    m_telemetryPollTimer.stop();
    m_hostTelemetrySupported = false;
    m_hostControlSupported = false;
    m_hostControlInFlight = false;
    m_hostControlSeq = 0;
    m_hostControlAction = 0;
    if (m_storageController) m_storageController->clearHostTelemetry();
    if (m_saveDefaultStep != SaveDefaultStep::Idle) {
        finishSaveDefault(false, QStringLiteral("连接已断开，已取消保存脱机默认"));
    }
    m_cardRange = 0;
    m_deviceRangeMask = 0x003fu;
    m_deviceAnalogChannels = m_model ? m_model->numChannels() : int(WD6522_CHANNEL_COUNT);
    resetSampleRateComboToDefault();
    resetMemDepthComboToDefault();
    if (m_channelSidebar)
        m_channelSidebar->resetToLegacyDevice(m_cardRange, m_deviceRangeMask, m_deviceAnalogChannels);
    if (m_paramPanel) m_paramPanel->setTriggerChannelCount(m_deviceAnalogChannels);
    if (m_quickBar && currentModel() == m_model)
        m_quickBar->setTriggerChannelCount(m_deviceAnalogChannels);
    if (hadCaps) {
        const double rateHz = selectedSampleRateHz();
        if (m_model && rateHz > 0.0) {
            for (int ch = 0; ch < m_model->numChannels(); ++ch) {
                m_model->channelWritable(ch).sampleRate = rateHz;
                m_model->channelWritable(ch).cardRange = m_cardRange;
            }
        }
        updateCaptureTiming();
        updateMeasurements();
        if (m_storageController && m_storageController->lastStorageInfo().valid)
            updateStorageUi();
    }
    updateAcquisitionControls();
}

MainWindow::MainWindow(QWidget *parent, Edition edition, ScopeDeviceBackend *injectedBackend)
    : QMainWindow(parent), m_edition(edition)
{
    ensureScopeUiResourcesLoaded();
    setAcceptDrops(true);
    if (injectedBackend && injectedBackend->isLocalBackend()) {
        m_edition = Edition::LocalPcie;
    }
    if (edition != Edition::LocalPcie && !injectedBackend) {
        WorkspacePresetIo::migrateLegacyNetworkSettings();
        const QSettings settings;
        m_deviceAddress = settings.value(QStringLiteral("network/address"), m_deviceAddress).toString();
        m_devicePort = static_cast<quint16>(settings.value(QStringLiteral("network/port"), m_devicePort).toUInt());
        m_sharePath = settings.value(QStringLiteral("network/share"), m_sharePath).toString();
    } else if (!isLocalEdition()) {
        WorkspacePresetIo::migrateLegacyNetworkSettings();
        const QSettings settings;
        m_deviceAddress = settings.value(QStringLiteral("network/address"), m_deviceAddress).toString();
        m_devicePort = static_cast<quint16>(settings.value(QStringLiteral("network/port"), m_devicePort).toUInt());
        m_sharePath = settings.value(QStringLiteral("network/share"), m_sharePath).toString();
    }

    m_model       = new WaveformModel(this, WD6522_CHANNEL_COUNT, true);
    m_replayModel = new WaveformModel(this, WD6522_CHANNEL_COUNT, false);

    if (injectedBackend) {
        m_comm = injectedBackend;
        if (!m_comm->parent()) m_comm->setParent(this);
    } else if (edition == Edition::LocalPcie) {
        m_comm = new LocalPcieBackend(m_model, this);
    } else {
        const QString savedMode = QSettings().value(QStringLiteral("device/accessMode"),
                                                    QStringLiteral("network")).toString().trimmed().toLower();
        const auto initMode = (savedMode == QLatin1String("local"))
            ? UnifiedDeviceBackend::AccessMode::LocalPcie
            : UnifiedDeviceBackend::AccessMode::Network;
        m_unifiedBackend = new UnifiedDeviceBackend(m_model, initMode, this);
        m_comm = m_unifiedBackend;
    }
    setWindowTitle(isLocalEdition()
        ? QStringLiteral("加固型存储示波器（本机直连版）")
        : QStringLiteral("加固型分布式存储示波器"));
    connect(m_comm, &ScopeDeviceBackend::uploadArrived, this, &MainWindow::onUploadArrived);
    connect(m_comm, &ScopeDeviceBackend::previewDataArrived, this,
            [this](uint32_t, uint64_t firstPoint, uint64_t, uint16_t, uint16_t pointCount, uint8_t flags, uint8_t) {
        if ((flags & FRAME_PREVIEW_FLAG_CONTINUOUS) &&
            !(flags & (FRAME_PREVIEW_FLAG_ROUND_START | FRAME_PREVIEW_FLAG_ROUND_END)) &&
            !m_finiteAcquisition)
            m_latestStreamPoint = qMax(m_latestStreamPoint, firstPoint + pointCount);
    });
    connect(m_comm, &ScopeDeviceBackend::errorOccurred, this, [this](const QString &msg) {
        statusBar()->showMessage(msg, 5000);
        appendLog(msg);
    });
    connect(m_comm, &ScopeDeviceBackend::connectionStateChanged,
            this, &MainWindow::onConnectionStateChanged);
    connect(m_comm, &ScopeDeviceBackend::queryIpResponded, this, [this](const ip_config_t &config) {
        const QString address = QStringLiteral("%1.%2.%3.%4")
            .arg(config.ip[0]).arg(config.ip[1]).arg(config.ip[2]).arg(config.ip[3]);
        appendLog(QStringLiteral("设备网卡 IP：%1").arg(address));
        statusBar()->showMessage(QStringLiteral("TCP 已连接到 %1:%2，设备网卡 IP %3")
                                 .arg(m_deviceAddress).arg(m_devicePort).arg(address), 5000);
    });
    connect(m_comm, &ScopeDeviceBackend::deviceInfoResponded, this, [this](const device_info_t &info) {
        if (info.card_range > FRAME_CARD_RANGE_WD7104 || info.analog_channels == 0) {
            appendLog(QStringLiteral("设备返回了无效的板卡信息"));
            return;
        }
        m_cardRange = info.card_range;
        m_deviceRangeMask = info.range_mask;
        m_deviceAnalogChannels = qBound(1, int(info.analog_channels), m_model->numChannels());
        if (!m_hasBoardCaps) {
            m_channelSidebar->setDeviceChannelCount(m_deviceAnalogChannels);
            if (info.card_range <= FRAME_CARD_RANGE_6522_40V)
                m_channelSidebar->setDeviceRanges(m_cardRange, m_deviceRangeMask);
        }
        if (m_paramPanel) m_paramPanel->setTriggerChannelCount(m_deviceAnalogChannels);
        if (m_quickBar && currentModel() == m_model)
            m_quickBar->setTriggerChannelCount(m_deviceAnalogChannels);
        if (m_model->trigSource() >= m_deviceAnalogChannels) {
            m_model->setTrigSource(0);
            if (m_paramPanel) {
                m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()), m_model->trigSource(),
                                            static_cast<int>(m_model->trigEdge()), m_model->trigLevel());
            }
            refreshQuickBarTriggerUi();
        }
        updateMeasurements();
        const QString cardDesc = (m_cardRange == FRAME_CARD_RANGE_WD7104)
            ? QStringLiteral("高速多档量程")
            : QStringLiteral("±%1 V").arg(m_cardRange == 0 ? 10 : 40);
        appendLog(QStringLiteral("输入量程类型：%1，模拟通道 %2")
                      .arg(cardDesc).arg(info.analog_channels));
    });
    connect(m_comm, &ScopeDeviceBackend::boardCapsResponded, this, [this](const board_caps_t &caps) {
        if (m_hasBoardCaps && m_boardCaps.board_id != caps.board_id) {
            cacheBoardLocalUiState(m_boardCaps.board_id);
        }
        m_boardSwitchPending = false;
        m_boardSwitchSeq = 0;
        const bool switched = m_hasBoardCaps && m_boardCaps.board_id != caps.board_id;
        m_boardCaps = caps;
        m_hasBoardCaps = true;
        m_cardRange = caps.card_range;
        m_deviceAnalogChannels = qBound(1, int(caps.analog_channels), m_model->numChannels());
        populateMemDepthComboForMaxUnits(caps.max_sample_len_k > 0u ? caps.max_sample_len_k : FRAME_CAPTURE_MAX_UNITS);

        if (switched) {
            restoreBoardLocalUiState(caps.board_id);
        }

        const quint32 validMask = (m_deviceAnalogChannels >= 32)
            ? 0xFFFFFFFFu : ((1u << m_deviceAnalogChannels) - 1u);
        bool anyEnabled = false;
        for (int ch = 0; ch < m_model->numChannels(); ++ch) {
            if (ch >= m_deviceAnalogChannels) {
                if (m_model->isChannelEnabled(ch)) m_model->setChannelEnabled(ch, false);
                if (m_model->channel(ch).visible) m_model->setChannelVisible(ch, false);
            } else if (m_model->isChannelEnabled(ch)) {
                anyEnabled = true;
            }
        }
        if (!anyEnabled && m_deviceAnalogChannels > 0) {
            m_model->setChannelEnabled(0, true);
            m_model->setChannelVisible(0, true);
        }
        if (m_plotArea) {
            for (WaveformWidget *plot : m_plotArea->widgets()) {
                if (!plot) continue;
                quint32 pm = plot->channelMask() & validMask;
                if (!pm) pm = 1u;
                plot->setChannelMask(pm);
                if (plot->focusChannel() >= m_deviceAnalogChannels)
                    plot->setFocusChannel(0);
            }
        }
        if (m_model->trigSource() >= m_deviceAnalogChannels) {
            m_model->setTrigSource(0);
            if (m_paramPanel) {
                m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()), m_model->trigSource(),
                                            static_cast<int>(m_model->trigEdge()), m_model->trigLevel());
            }
            refreshQuickBarTriggerUi();
        }

        if (m_channelSidebar) {
            m_channelSidebar->setDeviceBoardCaps(caps);
        }
        if (m_paramPanel) m_paramPanel->setTriggerChannelCount(m_deviceAnalogChannels);
        if (m_quickBar && currentModel() == m_model)
            m_quickBar->setTriggerChannelCount(m_deviceAnalogChannels);

        populateSampleRateComboFromCaps(caps);
        const double rateHz = selectedSampleRateHz();
        for (int ch = 0; ch < m_model->numChannels(); ++ch) {
            if (rateHz > 0.0) m_model->channelWritable(ch).sampleRate = rateHz;
            m_model->channelWritable(ch).cardRange = m_cardRange;
        }
        updateCaptureTiming();
        refreshFocusVerticalUi();
        refreshScopeSummary();
        updateMeasurements();
        if (m_storageController && m_storageController->lastStorageInfo().valid)
            updateStorageUi();

        if ((caps.cap_flags & (FRAME_BOARD_CAP_PRESET_PERSIST | FRAME_BOARD_CAP_STA_COLL)) != 0u) {
            m_hydrateFromDevicePending = true;
            m_comm->sendQueryActiveCfg();
            if ((caps.cap_flags & FRAME_BOARD_CAP_STA_COLL) != 0u) {
                m_activeCfgPollTimer.start();
            } else {
                m_activeCfgPollTimer.stop();
            }
        } else {
            m_hydrateFromDevicePending = false;
            m_hydrateAfterSwitch = false;
            m_activeCfgPollTimer.stop();
        }
        if ((caps.cap_flags & FRAME_BOARD_CAP_HOST_TELEMETRY) != 0u) {
            m_hostTelemetrySupported = true;
            m_comm->sendQueryHostTelemetry();
            updateTelemetryPollInterval();
        } else {
            m_hostTelemetrySupported = false;
            m_telemetryPollTimer.stop();
            if (m_storageController) {
                m_storageController->setHostTelemetryUnsupported(
                    caps.board_id, QStringLiteral("%1:%2").arg(m_deviceAddress).arg(m_devicePort));
            }
        }
        m_hostControlSupported = ((caps.cap_flags & FRAME_BOARD_CAP_HOST_CONTROL) != 0u);
        updateBoardControls();

        const QString modeName = (caps.board_id == FRAME_BOARD_ID_WD7104)
            ? QStringLiteral("高速模式")
            : (caps.board_id == FRAME_BOARD_ID_WD6522
                ? QStringLiteral("低速模式")
                : QStringLiteral("默认模式"));
        const QString maxRateText = m_sampleRateCombo && m_sampleRateCombo->count() > 0
            ? m_sampleRateCombo->itemText(0) : QStringLiteral("-");
        const QString impText = (caps.cap_flags & FRAME_BOARD_CAP_IMP_50OHM)
            ? QStringLiteral("，支持 50Ω") : QString();
        const QString infoMsg = QStringLiteral("当前采集模式：%1（%2 通道，最高 %3，%4 档量程%5）")
            .arg(modeName).arg(m_deviceAnalogChannels).arg(maxRateText).arg(caps.range_count).arg(impText);
        appendLog(infoMsg);
        statusBar()->showMessage(infoMsg, 6000);
    });
    connect(m_comm, &ScopeDeviceBackend::activeCfgResponded, this, &MainWindow::applyActiveCfgResponse);
    connect(m_comm, &ScopeDeviceBackend::hostTelemetryResponded, this, [this](const host_telemetry_t &t) {
        if (m_storageController) {
            m_storageController->setHostTelemetry(
                t, connectedBoardId(), QStringLiteral("%1:%2").arg(m_deviceAddress).arg(m_devicePort));
        }
    });
    connect(m_comm, &ScopeDeviceBackend::hostControlResponded, this, [this](uint8_t action, int32_t status) {
        const uint8_t effectiveAction = action ? action : m_hostControlAction;
        m_hostControlInFlight = false;
        m_hostControlSeq = 0;
        m_hostControlAction = 0;
        const bool isReboot = (effectiveAction == FRAME_HOST_CONTROL_FORCE_REBOOT);
        const QString actLabel = isReboot ? QStringLiteral("强制重启下位机（整机）")
                                          : QStringLiteral("重启下位机采集服务");
        if (status == FRAME_STATUS_OK) {
            const QString msg = isReboot
                ? QStringLiteral("下位机已确认强制重启整机，预计 25~40 秒后自动恢复连接...")
                : QStringLiteral("下位机已确认重启采集服务，预计 3~5 秒后自动恢复连接...");
            appendLog(QStringLiteral("[系统控制] %1").arg(msg));
            statusBar()->showMessage(msg, 15000);
            updateBoardControls();
            if (m_comm) {
                m_comm->expectPeerRestart(isReboot ? 5000 : 2500);
            }
        } else {
            const QString errMsg = QStringLiteral("%1被下位机拒绝（状态 %2）").arg(actLabel).arg(status);
            appendLog(QStringLiteral("[系统控制] %1").arg(errMsg));
            showStatusBarWarning(errMsg, 6000);
            updateBoardControls();
        }
    });
    connect(m_comm, &ScopeDeviceBackend::commandResponse, this,
            [this](uint8_t cmd, uint16_t seq, const QByteArray &payload) {
        if (m_saveDefaultStep != SaveDefaultStep::Idle && seq == m_saveDefaultSeq &&
            payload.size() == int(sizeof(status_resp_t)) &&
            static_cast<uint8_t>(payload.at(0)) == cmd &&
            qFromLittleEndian<qint32>(payload.constData() + 1) == FRAME_STATUS_OK) {
            advanceSaveDefaultStep();
        }
    });
    connect(m_comm, &ScopeDeviceBackend::commandFailed, this, [this](uint16_t seq, int32_t status) {
        if (m_boardSwitchPending && seq == m_boardSwitchSeq) {
            m_boardSwitchPending = false;
            m_boardSwitchSeq = 0;
            m_hydrateAfterSwitch = false;
            updateBoardControls();
            showStatusBarWarning(QStringLiteral("切换采集模式失败（状态 %1）").arg(status), 4000);
            return;
        }
        if (m_saveDefaultStep != SaveDefaultStep::Idle && seq == m_saveDefaultSeq) {
            finishSaveDefault(false, QStringLiteral("保存脱机默认失败（状态 %1）").arg(status));
            return;
        }
        if (m_hostControlInFlight && seq == m_hostControlSeq && status < 0) {
            m_hostControlInFlight = false;
            m_hostControlSeq = 0;
            m_hostControlAction = 0;
            updateBoardControls();
            const QString errMsg = QStringLiteral("下位机重启命令超时，请检查网络连接或设备状态");
            appendLog(QStringLiteral("[系统控制] %1").arg(errMsg));
            showStatusBarWarning(errMsg, 6000);
        }
    });
    m_activeCfgPollTimer.setInterval(3000);
    connect(&m_activeCfgPollTimer, &QTimer::timeout, this, [this]() {
        if (m_comm && m_comm->isConnected() && !m_running && m_hasBoardCaps &&
            (m_boardCaps.cap_flags & FRAME_BOARD_CAP_STA_COLL)) {
            m_comm->sendQueryActiveCfg();
        }
    });
    m_telemetryPollTimer.setInterval(10000);
    connect(&m_telemetryPollTimer, &QTimer::timeout, this, [this]() {
        if (m_comm && m_comm->isConnected() && m_hostTelemetrySupported) {
            m_comm->sendQueryHostTelemetry();
        }
    });

    m_acqController = new AcquisitionController(m_comm, m_model, this);
    connect(m_acqController, &AcquisitionController::acquisitionFinished,
            this, &MainWindow::onAcquisitionFinished);
    connect(m_acqController, &AcquisitionController::smbRecordStarted,
            this, [this](quint64 recordId, const QString &directory) {
                m_activeSmbRecordId = recordId;
                m_activeSmbRecordDir = directory;
                persistChannelNamesForSmbRecord(recordId, directory, true);
            });
    connect(m_acqController, &AcquisitionController::forceTriggerAvailabilityChanged,
            this, &MainWindow::updateTriggerControls);
    connect(&m_timeStatusTimer, &QTimer::timeout, m_comm, &ScopeDeviceBackend::sendQueryTimeStatus);
    connect(m_comm, &ScopeDeviceBackend::disconnected, this, [this] {
        m_timeStatusTimer.stop();
        m_telemetryPollTimer.stop();
        m_hostTelemetrySupported = false;
        if (m_storageController) m_storageController->clearHostTelemetry();
        m_liveRecTickTimer.stop();
        cancelAutoSetProbe();
        m_probeStamp = 0;
        m_needCurrentOffset = false;
        m_lastRecOverflowCount = 0;
        m_lastRecStatsId = 0;
        m_hasLastTimeStatus = false;
        hideLiveRecordingBanner(false);
        m_timeSyncLabel->setText(isLocalEdition()
            ? QStringLiteral("时间基准: 本机系统时钟")
            : QStringLiteral("时间同步: 未连接"));
        m_timeSyncLabel->setStyleSheet({});
        m_timeSyncLabel->setToolTip({});
    });
    connect(m_comm, &ScopeDeviceBackend::startAcqResponded, this, [this](uint64_t recordId) {
        if (!m_running || !m_sessionArchive || recordId == 0) return;
        m_lastRecStatsId = recordId;
        refreshLiveRecordingBannerTick();
    });
    connect(m_comm, &ScopeDeviceBackend::triggerRoundPublished, this, [this](quint64 recordId, quint32 round) {
        if (!m_running || !m_sessionArchive) return;
        updateLiveRecordingBannerForTriggerRound(recordId, round);
    });
    connect(m_comm, &ScopeDeviceBackend::recordStatsReceived, this, &MainWindow::handleRecordStats);
    m_liveRecTickTimer.setInterval(500);
    connect(&m_liveRecTickTimer, &QTimer::timeout, this, &MainWindow::refreshLiveRecordingBannerTick);
    m_autoSetProbeTimer.setSingleShot(true);
    connect(&m_autoSetProbeTimer, &QTimer::timeout, this, &MainWindow::completeAutoSetProbe);
    connect(m_comm, &ScopeDeviceBackend::timeSyncResponded, this, [this](time_sync_resp_t r, qint64 t4) {
        if (!m_probeStamp || r.client_send_epoch_ns != m_probeStamp) return;
        m_probeStamp = 0;
        if (!m_applyingOffset) {
            const qint64 rtt = (t4 - r.client_send_epoch_ns) - (r.server_send_epoch_ns - r.server_recv_epoch_ns);
            if (rtt >= 0 && (m_bestRtt < 0 || rtt < m_bestRtt)) {
                m_bestRtt = rtt;
                m_bestOffset = ((r.client_send_epoch_ns - r.server_recv_epoch_ns) + (t4 - r.server_send_epoch_ns)) / 2;
            }
            if (++m_probeCount < 3) { sendTimeProbe(false); return; }
            if (!r.ptp_locked && m_bestRtt >= 0) {
                // A previously PC-synchronised server timestamps probes with its corrected clock.
                // Its apply request takes an absolute correction to the raw clock.
                if (r.time_source == FRAME_TIME_SOURCE_PC_SYNC) m_needCurrentOffset = true;
                else { sendTimeProbe(true); return; }
            }
        }
        m_comm->sendQueryTimeStatus();
    });
    connect(m_comm, &ScopeDeviceBackend::timeStatusResponded, this, [this](time_status_t s) {
        if (m_needCurrentOffset) {
            m_needCurrentOffset = false;
            if (!s.ptp_locked && s.time_source == FRAME_TIME_SOURCE_PC_SYNC) {
                m_bestOffset += s.ptp_offset_ns;
                sendTimeProbe(true);
                return;
            }
        }
        m_hasLastTimeStatus = true;
        m_lastTimeStatus = s;
        refreshTimeSyncLabelFromCache();
    });
    connect(m_comm, &ScopeDeviceBackend::triggerOptionsChanged, this, [this]() {
        if (m_comm->isConnected() && m_comm->supportsBoardCaps()) {
            m_comm->sendQueryBoardCaps();
        } else if (m_comm->isConnected() && m_hasBoardCaps) {
            resetBoardCapsToDefault();
        }
        if (m_comm->isConnected() && m_comm->supportsTimeSync()) {
            triggerTimeSyncNow();
            m_timeStatusTimer.start(5000);
        } else if (m_comm->isConnected()) {
            m_timeStatusTimer.stop();
            m_timeSyncLabel->setText(isLocalEdition()
                ? QStringLiteral("时间基准: 本机系统时钟")
                : QStringLiteral("时间同步: 设备不支持"));
        }
        if (!m_scopeTriggerPolicyChosen) m_scopeAutoTrigger = m_comm->supportsAutoForce();
        updateTriggerControls();
        updateCaptureTiming();
    });
    connect(m_acqController, &AcquisitionController::progress, this, [this](const QString &message) {
        // 连续录盘收到下位机实测 record_stats_t 后由 handleRecordStats 独占更新，避免与预览进度互相覆写抖动
        const bool suppressForLiveStats = m_running && m_sessionArchive && !m_finiteAcquisition && m_recStatsArrived;
        if (suppressForLiveStats) return;
        if (m_recordingMode) m_paramPanel->setRecordingStatus(message);
        QString barMsg = message;
        barMsg.replace(QLatin1Char('\n'), QStringLiteral("  |  "));
        statusBar()->showMessage(barMsg, 5000);
    });
    connect(m_acqController, &AcquisitionController::shareReadingResumed, this, [this](bool finite) {
        if (!m_running) {
            m_storageAcqIndex = finite ? 1 : 0;
            if (m_storageContBtn && m_storageTrigBtn)
                (finite ? m_storageTrigBtn : m_storageContBtn)->setChecked(true);
            setRecordingMode(m_sessionRecordingMode);
        }
        m_finiteAcquisition = finite;
        m_singleCapture = false;
        m_sessionArchive = true;
        m_running = true;
        const int chCount = qMax(1, m_model ? m_model->enabledChannels().size() : 1);
        const double rateHz = selectedSampleRateHz();
        resetLiveRecordingBanner(true, double(chCount) * rateHz * 2.0 / 1000000.0, 0, chCount);
        updateAcquisitionControls();
    });

    m_protocolController = new ProtocolDecodeController(this);
    m_protocolController->setHost({
        [this]() { return m_stack && m_stack->currentWidget() == m_livePage; },
        [this]() { return m_model; },
        [this]() { return m_replayModel; },
        [this]() { return currentModel(); },
        [this]() { return m_plotArea; },
        [this]() { return m_replayPlotArea; },
        [this]() { return currentPlotArea(); },
        [this]() { return m_protocolDockWidget; },
        [this]() { return m_protocolPanel; },
        [this]() { return m_replayProtocolPanel; },
        [this]() { return currentProtocolPanel(); }
    });
    connect(m_protocolController, &ProtocolDecodeController::statusMessage,
            this, [this](const QString &msg, int ms) { statusBar()->showMessage(msg, ms); });
    m_errorMonitor = new ProtocolErrorMonitor(this);
    m_storageController = new DeviceStorageController(this);
    m_storageController->setHost({
        [this]() { return m_deviceAddress; },
        [this]() { return effectiveShareRoot(); },
        [this]() { return m_model ? m_model->enabledChannels().size() : 0; },
        [this](QString *rateText) -> quint64 {
            const int chCount = m_model ? m_model->enabledChannels().size() : 0;
            const double rate = selectedSampleRateHz();
            if (rateText)
                *rateText = (m_sampleRateCombo && rate > 0.0) ? m_sampleRateCombo->currentText() : QString();
            if (chCount <= 0 || rate <= 0.0) return 0;
            return quint64(chCount) * quint64(qRound64(rate)) * 2ULL;
        },
        [this]() { return m_running && m_sessionArchive; },
        [this]() {
            if (m_comm && m_comm->isConnected() && m_hostTelemetrySupported) {
                m_comm->sendQueryHostTelemetry();
            }
        },
        [this]() { return m_comm && m_comm->isConnected(); },
        [this]() { return m_comm && m_comm->isConnected() && m_hostControlSupported && !m_hostControlInFlight; },
        [this]() { requestHostControl(FRAME_HOST_CONTROL_RESTART_SERVICE, false); },
        [this]() { requestHostControl(FRAME_HOST_CONTROL_FORCE_REBOOT, false); }
    });
    connect(m_storageController, &DeviceStorageController::statusMessage,
            this, [this](const QString &msg, int ms) { statusBar()->showMessage(msg, ms); });
    connect(m_storageController, &DeviceStorageController::dialogVisibilityChanged,
            this, [this](bool) { updateTelemetryPollInterval(); });
    connect(m_storageController, &DeviceStorageController::remoteSharesUpdated,
            this, [this](const QString &, const QVector<SmbShareEntry> &shares) {
        if (m_recordPanel) m_recordPanel->setAvailableShares(shares);
        if (!shares.isEmpty()) {
            bool matchedCurrent = false;
            const QString curRoot = QDir::fromNativeSeparators(effectiveShareRoot());
            for (const SmbShareEntry &s : shares) {
                if (QDir::fromNativeSeparators(s.uncPath).compare(curRoot, Qt::CaseInsensitive) == 0) {
                    matchedCurrent = true;
                    break;
                }
            }
            if (!matchedCurrent && m_sharePath.isEmpty()) {
                m_sharePath = shares.first().uncPath;
                m_acqController->setSharePath(m_sharePath);
                QSettings().setValue(QStringLiteral("network/share"), m_sharePath);
            }
        }
    });

    m_repeatTimer.setSingleShot(true);
    m_repeatTimer.setInterval(kRepeatIntervalMs);
    connect(&m_repeatTimer, &QTimer::timeout, this, [this]() {
        if (m_repeatHasTriggered) startTriggerWaitHoldoff();
        else m_model->rearmTrigger();
        m_receiveRateTimer.invalidate();
        m_lastReceivePackets = m_comm->totalPackets();
        restartFiniteWithCurrentConfig(false);
    });
    m_reconfigureTimer.setSingleShot(true);
    m_reconfigureTimer.setInterval(350);
    connect(&m_reconfigureTimer, &QTimer::timeout, this, &MainWindow::applyLiveReconfigure);
    m_trigWaitHoldoffTimer.setSingleShot(true);
    connect(&m_trigWaitHoldoffTimer, &QTimer::timeout, this, [this]() {
        if (!m_running || !m_repeatCapture || m_stopping) return;
        m_showingTriggerWait = true;
        m_paramPanel->setTrigStateText(QStringLiteral("等待触发"));
        if (m_quickBar) m_quickBar->setTrigStateText(QStringLiteral("等待触发"));
        updateTriggerControls();
        if (!m_statusWarningTimer.isValid() || m_statusWarningTimer.elapsed() >= m_statusWarningHoldMs) {
            const QString waitMsg = QStringLiteral("网络定长采集，等待触发");
            m_lastRepeatStatusMessage.clear();
            if (statusBar()->currentMessage() != waitMsg)
                statusBar()->showMessage(waitMsg, 0);
        }
    });
    connect(m_acqController, &AcquisitionController::triggerCaptured, this, [this](quint8 event) {
        if (!m_running) return;
        m_recLastTriggerEvent = event;
        const QString text = triggerEventText(event);
        markTriggerActive(text.isEmpty() ? QStringLiteral("已触发") : text);
    });
    connect(m_acqController, &AcquisitionController::continuousStreamReset, this, [this]() {
        m_latestStreamPoint = 0;
        m_receiveRateTimer.invalidate();
        m_lastReceivePackets = m_comm->totalPackets();
        for (WaveformWidget *plot : m_plotArea->widgets()) plot->followLiveEdge();
    });
    connect(m_acqController, &AcquisitionController::continuousPreviewSnapshotReady, this,
            [this](double durationMs) {
        if (!m_running || m_finiteAcquisition || durationMs <= 0.0 || !m_plotArea) return;
        for (WaveformWidget *plot : m_plotArea->widgets()) {
            if (!plot) continue;
            if (plot->timeScaleMs() * 10.0 > durationMs * 1.15)
                plot->fitReplayToWindow();
            else
                plot->followLiveEdge();
        }
    });

    // 默认只启用和显示 CH0
    for (int i = 0; i < m_model->numChannels(); ++i) {
        m_model->setChannelEnabled(i, (i == 0));
        m_model->setChannelVisible(i, (i == 0));
    }

    connect(m_model, &WaveformModel::dataChanged, this, &MainWindow::onModelChanged);
    connect(m_model, &WaveformModel::channelDisplayChanged, this, [this](int ch) {
        if (m_channelSidebar) m_channelSidebar->syncChannelRow(ch);
        refreshFocusVerticalUi();
    });
    connect(m_model, &WaveformModel::channelConfigChanged, this, [this](int ch) {
        if (m_channelSidebar) m_channelSidebar->syncChannelRow(ch);
        refreshFocusVerticalUi();
        if (m_paramPanel) m_paramPanel->refreshCursorSources();
        if (m_fftDock && !m_fftDock->isHidden() && currentModel() == m_model &&
            m_model->fftConfig().enabled && m_model->fftConfig().sourceCh == ch)
            m_fftPanel->refreshSpectrum();
    });
    connect(m_model, &WaveformModel::processingChanged, this, [this]() {
        if (m_paramPanel) {
            m_paramPanel->syncMathUi(m_model->mathConfig());
            m_paramPanel->refreshCursorSources();
        }
        refreshFocusVerticalUi();
    });
    connect(m_replayModel, &WaveformModel::channelDisplayChanged, this, [this](int) {
        refreshFocusVerticalUi();
    });
    connect(m_replayModel, &WaveformModel::dataChanged, this, [this]() {
        if (currentModel() == m_replayModel) m_eyePanel->requestRefresh();
        if (m_fftDock && !m_fftDock->isHidden() && currentModel() == m_replayModel &&
            m_replayModel->fftConfig().enabled)
            m_replayFftPanel->refreshSpectrum();
        updateMeasurements();
        if (m_replayBrowser && m_replayBrowser->currentWidget() == m_fileReplayPane)
            syncReplayTimelineForFileMode();
        if (m_stack && m_stack->currentWidget() == m_replayPage)
            scheduleSerialDecode();
    });
    connect(m_replayModel, &WaveformModel::processingChanged, this, [this]() {
        if (m_replayParamPanel) {
            m_replayParamPanel->syncMathUi(m_replayModel->mathConfig());
            m_replayParamPanel->refreshCursorSources();
        }
        refreshFocusVerticalUi();
    });

    setupUi();
    setupMenus();
    setupToolbar();

    connect(&m_measurementWorker, &QFutureWatcher<MeasureBatchResult>::finished, this, [this]() {
        m_measurementInFlight = false;
        const bool recordStats = m_pendingStatsSample;
        m_pendingStatsSample = false;
        if (m_workerRevision == m_measurementRevision && m_measuredModel == currentModel()) {
            auto *mp = m_measuredModel == m_model ? m_measurePanel : m_replayMeasurePanel;
            const auto batch = m_measurementWorker.result();
            if (batch.hasDual)
                mp->applyDualResult(batch.dual);
            mp->beginRowCount(m_measuredChannels.size());
            for (int row = 0; row < batch.rows.size(); ++row) {
                const int ch = m_measuredChannels.at(row);
                const bool isMath = (ch == WaveformModel::kMathChannelIndex);
                const QString label = isMath ? QStringLiteral("M1") : m_measuredModel->channel(ch).displayName(ch);
                const QColor col = isMath ? m_measuredModel->mathConfig().color : m_measuredModel->channel(ch).color;
                const QString unit = isMath ? QStringLiteral("V") : m_measuredModel->channel(ch).unit;
                mp->updateRow(row, ch, label, col, unit, batch.rows.at(row).result, recordStats, batch.rows.at(row).tip);
            }
        }
        if (m_measurementPending) fillMeasureTable();
    });
    connect(&m_autoSetWatcher, &QFutureWatcher<AutoSetWorkerResult>::finished,
            this, &MainWindow::applyAutoSetWorkerResult);

    connect(m_model, &WaveformModel::capturePreviewChanged, this, [this]() {
        const auto &preview = m_model->capturePreview();
        if (!preview.received) return;
        const bool firstPlace = !m_captureViewportPlaced;
        if (firstPlace) m_captureViewportPlaced = true;
        for (auto *plot : m_plotArea->widgets()) {
            if (!plot) continue;
            if (firstPlace && m_sessionRecordingMode) {
                if (!plot->isUserDragging()) plot->showCaptureStart();
            } else {
                plot->syncViewportToCapture();
            }
        }
    });

    auto bindViewUpdates = [this](PlotArea *area, ParameterPanel *panel) {
        connect(area, &PlotArea::activeViewChanged, this,
                [this, area, panel](WaveformWidget *widget, double timeScaleMs,
                                   double voltPerDiv, double timeOffsetMs, double voltageOffsetV) {
            if (!widget || currentPlotArea() != area) return;
            bool timeScaleChanged = false;
            if (area == m_plotArea) {
                timeScaleChanged = !qFuzzyCompare(1.0 + timeScaleMs, 1.0 + m_lastLiveTimeScaleMs);
                m_lastLiveTimeScaleMs = timeScaleMs;
            }
            if (m_quickBar) {
                m_quickBar->syncHorizontal(timeScaleMs, widget->horizontalPositionMs(),
                                           widget->zoomEnabled(), widget->zoomFactor());
            }
            if (m_sessionZoomBtn && widget == activePlot()) {
                const QSignalBlocker b(m_sessionZoomBtn);
                m_sessionZoomBtn->setChecked(widget->zoomEnabled());
                m_sessionZoomBtn->setText(widget->zoomEnabled()
                    ? QStringLiteral("Zoom %1×").arg(widget->zoomFactor(), 0, 'g', 3)
                    : QStringLiteral("Zoom"));
            }
            refreshFocusVerticalUi();
            refreshScopeSummary();
            if (panel->scopeAll())
                area->applyView(timeScaleMs, voltPerDiv, timeOffsetMs, voltageOffsetV);
            else if (m_timeLinkedAreas.contains(area))
                area->applyTimeView(timeScaleMs, timeOffsetMs);

            if (area == m_plotArea && timeScaleChanged) {
                if (m_autoRollEnabled && !m_recordingMode) {
                    const bool rollNow = !triggeredAcquisition();
                    for (WaveformWidget *p : m_plotArea->widgets()) p->setRollActive(rollNow);
                    updateAcquisitionControls();
                }
                if (!m_recordingMode) updateCaptureTiming();
                int keepLen = 0, keepOff = 0;
                if (canLiveReconfigure() &&
                    ((m_finiteAcquisition && !m_recordingMode && !activeHardwareCoversScopeView(keepLen, keepOff)) ||
                     (!m_singleCapture && m_finiteAcquisition != triggeredAcquisition()))) {
                    scheduleLiveReconfigure();
                }
            }
            if (m_measureRangeCombo && m_measureRangeCombo->currentIndex() != 0 &&
                m_measureRangeCombo->currentIndex() != 3 &&
                !(area == m_replayPlotArea && m_replayBrowser->currentWidget() == m_recordPanel))
                updateMeasurements();
            if (area == m_replayPlotArea && m_replayBrowser &&
                m_replayBrowser->currentWidget() == m_fileReplayPane) {
                syncReplayTimelineForFileMode();
            }
            if (currentPlotArea() == area)
                scheduleSerialDecode();
        });
    };
    bindViewUpdates(m_plotArea, m_paramPanel);
    bindViewUpdates(m_replayPlotArea, m_replayParamPanel);

    if (m_replayTimelineBar) {
        connect(m_replayTimelineBar, &ReplayTimelineBar::viewStartRequested, this,
                [this](double startFromStartMs) {
            if (!m_replayBrowser || m_replayBrowser->currentWidget() != m_fileReplayPane) return;
            auto *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr;
            if (!plot || plot->replayRecord()) return;
            const double dur = plot->timelineDurationMs();
            const double win = plot->timeScaleMs() * 10.0;
            const double maxOffset = qMax(0.0, dur - win);
            const double targetOffset = qBound(0.0, dur - (startFromStartMs + win), maxOffset);
            plot->setTimeOffsetMs(targetOffset);
            syncReplayTimelineForFileMode();
        });
        connect(m_replayTimelineBar, &ReplayTimelineBar::fitFullRequested, this, [this]() {
            if (!m_replayBrowser || m_replayBrowser->currentWidget() != m_fileReplayPane) return;
            auto *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr;
            if (!plot || plot->replayRecord()) return;
            plot->fitReplayToWindow();
            syncReplayTimelineForFileMode();
        });
    }

    connect(m_paramPanel, &ParameterPanel::requestScopeChanged, this, &MainWindow::onScopeChanged);
    connect(m_replayParamPanel, &ParameterPanel::requestScopeChanged, this, &MainWindow::onScopeChanged);

    m_replayModel->setExternalState(QStringLiteral("REPLAY"));
    statusBar()->showMessage(QStringLiteral("就绪"));

    m_running = false;
    m_model->setRunning(false);
    loadStateFromSettings();
    updateAcquisitionControls();
    updateMeasurements();

    m_autoConnectTimer = new QTimer(this);
    m_autoConnectTimer->setSingleShot(true);
    connect(m_autoConnectTimer, &QTimer::timeout, this, &MainWindow::tryAutoConnect);
    m_autoConnectTimer->start(500);

    refreshScopeSummary();
    refreshDeviceStorageInfo(false);
}

MainWindow::~MainWindow()
{
    if (m_autoConnectTimer) m_autoConnectTimer->stop();
    m_activeCfgPollTimer.stop();
    m_telemetryPollTimer.stop();
    m_repeatCapture = false;
    m_repeatTimer.stop();
    m_reconfigureTimer.stop();
    m_trigWaitHoldoffTimer.stop();
    if (m_refreshTimer) m_refreshTimer->stop();
    if (m_errorMonitor) m_errorMonitor->stop();
    if (m_eyePanel) m_eyePanel->shutdown();
    if (m_protocolController) m_protocolController->shutdown();
    if (m_storageController) m_storageController->shutdown();
    if (m_measurementWorker.isRunning()) m_measurementWorker.waitForFinished();
    ++m_autoSetGeneration;
    if (m_autoSetWatcher.isRunning()) m_autoSetWatcher.waitForFinished();
    if (m_comm) m_comm->disconnect(this);
    m_acqController->stop();
    m_comm->disconnectFromDevice();
    m_paramPanel->clearBinding();
    m_replayParamPanel->clearBinding();
    if (m_generalDock) m_generalDock->disconnect(this);
    if (m_generalDock && m_topConsoleBox) m_generalDock->disconnect(m_topConsoleBox);
    if (m_quickBar) m_quickBar->disconnect(this);
}

TcpCommManager *MainWindow::commManager() const
{
    if (m_unifiedBackend)
        return m_unifiedBackend->isLocalBackend() ? nullptr : m_unifiedBackend->networkBackend();
    return qobject_cast<TcpCommManager *>(m_comm);
}

bool MainWindow::switchDeviceAccessMode(bool localPcie)
{
    if (!m_unifiedBackend) return false;
    const auto target = localPcie
        ? UnifiedDeviceBackend::AccessMode::LocalPcie
        : UnifiedDeviceBackend::AccessMode::Network;
    if (m_unifiedBackend->accessMode() == target) {
        syncAccessModeUi();
        return true;
    }
    if (m_running) {
        showStatusBarWarning(QStringLiteral("请先停止当前采集，再切换设备接入模式"), 3000);
        syncAccessModeUi();
        return false;
    }

    resetBoardCapsToDefault();
    m_unifiedBackend->setAccessMode(target);
    QSettings().setValue(QStringLiteral("device/accessMode"),
                         localPcie ? QStringLiteral("local") : QStringLiteral("network"));
    if (m_storageController) m_storageController->clearStorageInfo();
    syncAccessModeUi();
    updateConnectionUI(m_comm->connectionState());
    updateAcquisitionControls();
    tryAutoConnect();

    const QString tip = localPcie
        ? QStringLiteral("已切换至「本机 PCIe 采集卡直连」模式")
        : QStringLiteral("已切换至「远程下位机 (TCP/IP)」模式");
    statusBar()->showMessage(tip, 4000);
    appendLog(tip);
    ScopeToast::showToast(this, tip, ScopeToast::Level::Info, 2600);
    return true;
}

void MainWindow::syncAccessModeUi()
{
    const bool local = isLocalEdition();
    setWindowTitle(local
        ? QStringLiteral("加固型存储示波器（本机直连模式）")
        : QStringLiteral("加固型分布式存储示波器"));
    if (m_modeNetworkAct) m_modeNetworkAct->setChecked(!local);
    if (m_modeLocalAct) m_modeLocalAct->setChecked(local);
    if (m_timeSyncMenuAct) m_timeSyncMenuAct->setVisible(!local);
    if (m_netSettingMenuAct) m_netSettingMenuAct->setVisible(!local);
    if (m_localDirMenuAct) m_localDirMenuAct->setVisible(local);
    if (m_rescanLocalMenuAct) m_rescanLocalMenuAct->setVisible(local);
    if (m_restartServiceAct) m_restartServiceAct->setVisible(!local);
    if (m_forceRebootAct) m_forceRebootAct->setVisible(!local);
    if (m_resumeReadMenuAct) m_resumeReadMenuAct->setVisible(!local);
    if (m_storageMenuAct) {
        m_storageMenuAct->setText(local
            ? QStringLiteral("本地磁盘容量...")
            : QStringLiteral("下位机状态与容量..."));
    }
    if (m_timeSyncLabel) {
        m_timeSyncLabel->setText(local ? QStringLiteral("本机时钟") : QStringLiteral("未对时"));
    }
}

bool MainWindow::openDroppedOrCliPath(const QString &filePath, QString *errOut)
{
    const QFileInfo fi(filePath.trimmed());
    if (!fi.exists()) {
        if (errOut) *errOut = QStringLiteral("文件或目录不存在：%1").arg(filePath);
        return false;
    }
    const QString suffix = fi.suffix().toLower();
    if (fi.isFile() &&
        (suffix == QLatin1String("json") || suffix == QLatin1String("wdcfg")) &&
        fi.fileName().compare(QStringLiteral("record.json"), Qt::CaseInsensitive) != 0) {
        const bool ok = loadPresetFromFile(fi.absoluteFilePath(), errOut);
        if (ok) {
            ScopeToast::showToast(this,
                QStringLiteral("已导入工作区预设：%1").arg(fi.fileName()),
                ScopeToast::Level::Success, 2600);
        }
        return ok;
    }
    const bool ok = openReplayFile(fi.absoluteFilePath(), errOut);
    if (ok) {
        ScopeToast::showToast(this,
            QStringLiteral("已打开回放：%1").arg(fi.fileName()),
            ScopeToast::Level::Success, 2600);
    }
    return ok;
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (!event || !event->mimeData() || !event->mimeData()->hasUrls()) {
        QMainWindow::dragEnterEvent(event);
        return;
    }
    for (const QUrl &url : event->mimeData()->urls()) {
        if (!url.isLocalFile()) continue;
        const QFileInfo fi(url.toLocalFile());
        if (!fi.exists()) continue;
        const QString ext = fi.suffix().toLower();
        if (fi.isDir() || ext == QLatin1String("tdms") || ext == QLatin1String("csv") ||
            ext == QLatin1String("bin") || ext == QLatin1String("raw") ||
            ext == QLatin1String("json") || ext == QLatin1String("wdcfg")) {
            event->acceptProposedAction();
            return;
        }
    }
    QMainWindow::dragEnterEvent(event);
}

void MainWindow::dropEvent(QDropEvent *event)
{
    if (!event || !event->mimeData() || !event->mimeData()->hasUrls()) {
        QMainWindow::dropEvent(event);
        return;
    }
    for (const QUrl &url : event->mimeData()->urls()) {
        if (!url.isLocalFile()) continue;
        const QString localPath = url.toLocalFile();
        QString err;
        if (openDroppedOrCliPath(localPath, &err)) {
            event->acceptProposedAction();
            return;
        }
        if (!err.isEmpty()) {
            ScopeToast::showToast(this, QStringLiteral("打开失败：%1").arg(err),
                                  ScopeToast::Level::Error, 4000);
            statusBar()->showMessage(err, 5000);
            return;
        }
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    saveStateToSettings();
    QMainWindow::closeEvent(event);
}

QToolButton *MainWindow::storageStatusButton() const
{
    return m_storageController ? m_storageController->statusButton() : nullptr;
}

const SerialDecoderConfig &MainWindow::serialConfig() const
{
    return m_protocolController->config();
}

const SpiDecoderConfig &MainWindow::spiConfig() const
{
    return m_protocolController->spiConfig();
}

ProtocolBusKind MainWindow::activeDecodeBus() const
{
    return m_protocolController->activeBus();
}

void MainWindow::selectSpiDecodeMode()
{
    selectDecodeBus(DecodeBus::Spi, QStringLiteral("SPI"));
}

ConnectionSettingsDialog *MainWindow::activeConnectionDialog() const
{
    return m_storageController ? m_storageController->activeConnectionDialog() : nullptr;
}

const QVector<SmbShareEntry> &MainWindow::remoteShares() const
{
    return m_storageController->remoteShares();
}

void MainWindow::onConnectionStateChanged(ScopeDeviceBackend::ConnState state)
{
    updateConnectionUI(state);
    updateTriggerControls();
    if (state != ScopeDeviceBackend::Connected) {
        m_reconfigureTimer.stop();
        m_trigWaitHoldoffTimer.stop();
        resetBoardCapsToDefault();
    }
    if (state != ScopeDeviceBackend::Connected && m_repeatCapture) {
        m_repeatCapture = false;
        if (m_repeatTimer.isActive()) {
            m_repeatTimer.stop();
            onAcquisitionFinished(true, false, QStringLiteral("设备断开，重复触发已停止"));
        }
    }

    if (isLocalEdition()) {
        switch (state) {
        case ScopeDeviceBackend::Connected: {
            const QString msg = m_comm->backendStatusText().isEmpty()
                ? QStringLiteral("本机采集卡已就绪") : m_comm->backendStatusText();
            statusBar()->showMessage(msg, 4000);
            appendLog(msg);
            m_comm->sendQueryDeviceInfo();
            m_comm->sendQueryTriggerOptions();
            refreshDeviceStorageInfo(false);
            break;
        }
        case ScopeDeviceBackend::Disconnected: {
            const QString msg = m_comm->backendStatusText().isEmpty()
                ? QStringLiteral("未检测到本地采集卡（离线回放/分析模式）") : m_comm->backendStatusText();
            statusBar()->showMessage(msg, 5000);
            appendLog(msg);
            refreshDeviceStorageInfo(false);
            break;
        }
        case ScopeDeviceBackend::Connecting:
            statusBar()->showMessage(QStringLiteral("正在扫描本地 PCIe 采集卡..."), 2000);
            break;
        case ScopeDeviceBackend::Reconnecting:
            break;
        }
        return;
    }

    switch (state) {
    case ScopeDeviceBackend::Connected:
        statusBar()->showMessage(QStringLiteral("设备已连接"), 3000);
        appendLog(QStringLiteral("设备连接成功"));
        if (!m_sharePath.isEmpty() && !sharePathMatchesHost(m_sharePath, m_deviceAddress)) {
            m_sharePath.clear();
            m_acqController->setSharePath(QString());
            QSettings().setValue(QStringLiteral("network/share"), m_sharePath);
            updateConnectionUI(state);
        }
        m_comm->sendQueryIp();
        m_comm->sendQueryDeviceInfo();
        m_comm->sendQueryTriggerOptions();
        refreshRemoteShares(m_deviceAddress);
        refreshDeviceStorageInfo(false);
        break;
    case ScopeDeviceBackend::Disconnected:
        statusBar()->showMessage(QStringLiteral("设备已断开"), 3000);
        appendLog(QStringLiteral("设备已断开"));
        break;
    case ScopeDeviceBackend::Connecting:
        statusBar()->showMessage(QStringLiteral("正在连接设备..."), 2000);
        break;
    case ScopeDeviceBackend::Reconnecting:
        statusBar()->showMessage(QStringLiteral("设备连接断开，正在自动重连..."), 3000);
        appendLog(QStringLiteral("设备连接断开，正在自动重连..."));
        break;
    }
}

void MainWindow::updateConnectionUI(ScopeDeviceBackend::ConnState state)
{
    if (!m_connStatusLabel) return;
    if (isLocalEdition()) {
        const bool connected = (state == ScopeDeviceBackend::Connected);
        const bool scanning = (state == ScopeDeviceBackend::Connecting);
        const QString statusTxt = connected ? QStringLiteral("● 本机就绪")
            : (scanning ? QStringLiteral("● 扫描板卡中") : QStringLiteral("● 离线模式"));
        const QString color = connected ? QStringLiteral("#4ADE80")
            : (scanning ? QStringLiteral("#FBBF24") : QStringLiteral("#8FA6BF"));
        m_connStatusLabel->setText(statusTxt);
        m_connStatusLabel->setStyleSheet(QStringLiteral(
            "color:%1; background:transparent; border:none; font-weight:600; font-size:11px; padding:0px 2px;")
            .arg(color));
        m_connButton->setText(QStringLiteral("重扫板卡"));
        m_connButton->setToolTip(QStringLiteral("重新探测本机高速 4 路与低速 32 路采集卡"));
        if (m_connSettingsBtn) {
            const QString dir = QDir::toNativeSeparators(effectiveShareRoot());
            const QString modeTag = m_hasBoardCaps
                ? (m_boardCaps.board_id == FRAME_BOARD_ID_WD7104
                    ? QStringLiteral("高速 4 路") : QStringLiteral("低速 %1 路").arg(m_deviceAnalogChannels))
                : QStringLiteral("本地目录");
            m_connSettingsBtn->setText(QStringLiteral("%1 ▾").arg(modeTag));
            m_connSettingsBtn->setToolTip(QStringLiteral("点击选择本地录盘与回放根目录\n当前目录：%1").arg(dir));
        }
        return;
    }

    struct StateInfo { const char *text; const char *color; };
    static const StateInfo kInfo[] = {
        {"未连接", "#8FA6BF"},
        {"连接中", "#FBBF24"},
        {"已连接", "#4ADE80"},
        {"重连中", "#FBBF24"}
    };
    const int idx = qBound(0, static_cast<int>(state), 3);
    const bool connected = (state == ScopeDeviceBackend::Connected);
    const bool attempting = (state == ScopeDeviceBackend::Connecting || state == ScopeDeviceBackend::Reconnecting);
    m_connStatusLabel->setText(QStringLiteral("● %1").arg(QString::fromUtf8(kInfo[idx].text)));
    m_connStatusLabel->setStyleSheet(QStringLiteral(
        "color:%1; background:transparent; border:none; font-weight:600; font-size:11px; padding:0px 2px;")
        .arg(QLatin1String(kInfo[idx].color)));
    m_connButton->setText(connected ? QStringLiteral("断开")
                        : (attempting ? QStringLiteral("停止") : QStringLiteral("连接")));
    m_connButton->setToolTip(connected
        ? QStringLiteral("断开当前设备 %1:%2").arg(m_deviceAddress).arg(m_devicePort)
        : (attempting
            ? QStringLiteral("停止连接 / 取消自动重连 (%1:%2)").arg(m_deviceAddress).arg(m_devicePort)
            : QStringLiteral("连接目标设备 %1:%2").arg(m_deviceAddress).arg(m_devicePort)));
    if (m_connSettingsBtn) {
        const QString boardTag = m_hasBoardCaps
            ? (m_boardCaps.board_id == FRAME_BOARD_ID_WD7104 ? QStringLiteral(" · WD7104") : QStringLiteral(" · WD6522"))
            : QString();
        m_connSettingsBtn->setText(QStringLiteral("%1%2 ▾").arg(m_deviceAddress, boardTag));
        m_connSettingsBtn->setToolTip(QStringLiteral("点击打开连接与共享设置\n当前目标：%1:%2\n共享目录：%3")
            .arg(m_deviceAddress).arg(m_devicePort).arg(QDir::toNativeSeparators(effectiveShareRoot())));
    }
    if (auto *dlg = activeConnectionDialog())
        dlg->setConnectionState(state, m_deviceAddress, m_devicePort);
}

void MainWindow::onConnectBtnClicked()
{
    if (isLocalEdition()) {
        if (m_running) {
            showStatusBarWarning(QStringLiteral("请先停止采集，再重新扫描本地板卡"), 3000);
            return;
        }
        m_comm->rescanLocalBoards();
        return;
    }
    if (m_comm->connectionState() != ScopeDeviceBackend::Disconnected) m_comm->disconnectFromDevice();
    else tryAutoConnect();
}

void MainWindow::tryAutoConnect()
{
    if (isLocalEdition()) {
        m_acqController->setDeviceAddress(QStringLiteral("local"));
        m_acqController->setSharePath(m_comm->localStorageRoot());
        m_comm->connectToDevice(QHostAddress::LocalHost, 0);
        return;
    }
    QSettings settings;
    m_deviceAddress = settings.value(QStringLiteral("network/address"), m_deviceAddress).toString();
    m_devicePort = static_cast<quint16>(settings.value(QStringLiteral("network/port"), m_devicePort).toUInt());
    m_sharePath = settings.value(QStringLiteral("network/share")).toString();
    m_acqController->setDeviceAddress(m_deviceAddress);
    m_acqController->setSharePath(m_sharePath);
    QHostAddress addr(m_deviceAddress);
    if (addr.isNull()) {
        statusBar()->showMessage(QStringLiteral("无效的设备地址"), 3000);
        return;
    }
    m_comm->connectToDevice(addr, m_devicePort);
}

void MainWindow::startStop()
{
    if (!m_running && m_remoteStandaloneActive && m_comm && m_comm->isConnected()) {
        m_comm->sendStopAcq();
        statusBar()->showMessage(QStringLiteral("已发送停止物理开关脱机录盘命令"), 3000);
        QTimer::singleShot(150, m_comm, &ScopeDeviceBackend::sendQueryActiveCfg);
        return;
    }
    if (m_running) {
        m_stopping = true;
        m_reconfigureTimer.stop();
        m_trigWaitHoldoffTimer.stop();
        m_repeatCapture = false;
        if (m_repeatTimer.isActive()) {
            m_repeatTimer.stop();
            onAcquisitionFinished(true, true, QStringLiteral("已停止重复触发"));
        } else {
            m_acqController->stop();
        }
        return;
    }
    const bool triggered = triggeredAcquisition();
    startAcquisition(triggered, triggered);
}

void MainWindow::singleShot()
{
    if (!m_running && triggeredAcquisition())
        startAcquisition(true, false);
}

void MainWindow::forceTrigger()
{
    if (!m_comm->isConnected() || !triggeredAcquisition()) return;
    if (m_comm->supportsForceCapture()) {
        if (!m_running) {
            startAcquisition(true, false, true);
            return;
        }
        if (m_repeatTimer.isActive()) {
            m_repeatTimer.stop();
            m_reconfigureTimer.stop();
            m_model->rearmTrigger();
            restartFiniteWithCurrentConfig(true);
            updateTriggerControls();
            return;
        }
    }
    m_acqController->forceTrigger();
}

void MainWindow::applyHalfTriggerLevel()
{
    WaveformModel *model = currentModel();
    WaveformWidget *w = activePlot();
    ParameterPanel *panel = currentParamPanel();
    if (!model || !w || !panel) return;
    const bool live = (model == m_model);
    if (live && m_running && m_sessionArchive) return;

    const int src = qBound(0, model->trigSource(), model->numChannels() - 1);
    double rate = 0.0;
    const QVector<double> phys = model->recentPhysicalSamples(src, 65536, &rate);
    double targetLevel = 0.0;
    if (!phys.isEmpty()) {
        const auto mm = std::minmax_element(phys.cbegin(), phys.cend());
        targetLevel = 0.5 * (*mm.first + *mm.second);
        targetLevel = std::round(targetLevel * 1000.0) / 1000.0;
    }
    model->setTrigLevel(targetLevel);
    if (live) m_plotArea->applyTriggerLevel(targetLevel);
    else if (panel->scopeAll()) m_replayPlotArea->applyTriggerLevel(targetLevel);
    else w->setTriggerLevel(targetLevel);
    panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                         static_cast<int>(model->trigEdge()), targetLevel);
    refreshQuickBarTriggerUi();
    if (live && canLiveReconfigure()) scheduleLiveReconfigure();
    statusBar()->showMessage(QStringLiteral("50% 触发电平：%1 = %2 V")
                                 .arg(model->channel(src).displayName(src))
                                 .arg(targetLevel, 0, 'f', 3), 3000);
}

void MainWindow::resetT0ToCenter()
{
    const bool live = currentPlotArea() == m_plotArea;
    if (WaveformModel *m = currentModel()) m->setTrigHorizontalPos(0.0);
    for (auto *w : currentPlotArea()->widgets()) {
        if (!w) continue;
        if (live) w->resetHorizontalPositionToReference();
        else w->resetHorizontalPositionToZero();
    }
    refreshQuickBarHorizontalUi();
    if (live && !m_recordingMode) updateCaptureTiming();
    int keepLen = 0, keepOff = 0;
    if (live && canLiveReconfigure() &&
        (!m_finiteAcquisition || m_recordingMode || !activeHardwareCoversScopeView(keepLen, keepOff))) {
        scheduleLiveReconfigure();
    }
    const int pct = selectedScopeTrigPosPercent();
    const QString liveDesc = (pct == 50)
        ? QStringLiteral("已恢复 T0 居中对齐（50% 预触发）")
        : QStringLiteral("已对齐 T0 触发参考位置（%1% 预触发）").arg(pct);
    statusBar()->showMessage(live ? liveDesc : QStringLiteral("已定位到 T0 / 记录起点"), 2500);
}

bool MainWindow::canLiveReconfigure() const
{
    return m_running && !m_stopping && !m_sessionArchive && m_comm && m_comm->isConnected();
}

void MainWindow::scheduleLiveReconfigure(int delayMs)
{
    if (!canLiveReconfigure()) return;
    m_reconfigureTimer.start(qMax(10, delayMs));
}

QString MainWindow::effectiveTrigStateText() const
{
    if (m_running && m_repeatCapture && m_repeatHasTriggered && !m_showingTriggerWait &&
        !m_displayedRepeatTrigState.isEmpty())
        return m_displayedRepeatTrigState;
    return m_model->trigStateText();
}

void MainWindow::startTriggerWaitHoldoff()
{
    if (!m_running || !m_repeatCapture || m_stopping || m_trigWaitHoldoffTimer.isActive()) return;
    const bool channelAuto = (m_running ? m_sessionRecordingMode : m_recordingMode)
        ? m_storageAutoTrigger : m_scopeAutoTrigger;
    const bool isChan = m_model->trigMode() != TrigMode::Software;
    const int holdoffMs = (isChan && channelAuto && m_comm->supportsAutoForce()) ? 650 : 300;
    m_trigWaitHoldoffTimer.start(holdoffMs);
}

void MainWindow::markTriggerActive(const QString &stateText)
{
    m_trigWaitHoldoffTimer.stop();
    m_repeatHasTriggered = true;
    m_showingTriggerWait = false;
    m_displayedRepeatTrigState = stateText;
    if (m_stack && m_stack->currentWidget() == m_livePage) {
        m_paramPanel->setTrigStateText(stateText);
        if (m_quickBar) m_quickBar->setTrigStateText(stateText);
    }
}

void MainWindow::showStatusBarWarning(const QString &message, int holdMs)
{
    m_statusWarningHoldMs = holdMs;
    m_statusWarningTimer.start();
    statusBar()->showMessage(message, qMax(holdMs, 5000));
}

void MainWindow::applyLiveReconfigure()
{
    if (!canLiveReconfigure()) return;
    for (WaveformWidget *w : m_plotArea->widgets()) {
        if (w && w->isUserDragging()) {
            m_reconfigureTimer.start(200);
            return;
        }
    }
    const bool wantFinite = triggeredAcquisition();
    const bool switchingMode = (wantFinite != m_finiteAcquisition);
    if (switchingMode) {
        m_repeatTimer.stop();
        m_trigWaitHoldoffTimer.stop();
        m_finiteAcquisition = wantFinite;
        m_repeatCapture = wantFinite && !m_singleCapture;
        m_captureViewportPlaced = false;
        if (!wantFinite) {
            m_model->clearAllBuffers();
            for (auto *w : m_plotArea->widgets()) w->followLiveEdge();
        }
    }

    ch_cfg_t channels{};
    module_cfg_t module{};
    uint32_t mask = 0;
    AcqExtConfig ext{};
    if (!prepareAcquisitionConfig(m_finiteAcquisition, m_repeatCapture,
                                  AcquisitionController::DataMode::Network,
                                  channels, module, mask, ext, false))
        return;
    m_statusWarningHoldMs = 0;
    m_statusWarningTimer.invalidate();
    if (!switchingMode && !m_autoSetProbeActive && m_acqController->matchesConfig(channels, module, mask, ext)) return;

    if (m_repeatTimer.isActive()) {
        m_repeatTimer.stop();
        if (m_repeatHasTriggered) startTriggerWaitHoldoff();
        else m_model->rearmTrigger();
        m_receiveRateTimer.invalidate();
        m_lastReceivePackets = m_comm->totalPackets();
        m_acqController->restartFiniteCapture(channels, module, mask, false, ext);
        updateTriggerControls();
        return;
    }
    if (m_finiteAcquisition && (!m_singleCapture || m_acqController->canPreemptSingleShot())) {
        if (m_repeatCapture && m_repeatHasTriggered) startTriggerWaitHoldoff();
        else m_model->rearmTrigger();
    }
    m_acqController->reconfigure(channels, module, mask, m_singleCapture, ext);
    updateAcquisitionControls();
}

void MainWindow::restartFiniteWithCurrentConfig(bool force)
{
    ch_cfg_t channels{};
    module_cfg_t module{};
    uint32_t mask = 0;
    AcqExtConfig ext{};
    const auto mode = m_sessionArchive ? AcquisitionController::DataMode::Smb
                                       : AcquisitionController::DataMode::Network;
    bool userDraggingPlot = false;
    if (m_plotArea) {
        for (WaveformWidget *plot : m_plotArea->widgets()) {
            if (plot && plot->isUserDragging()) {
                userDraggingPlot = true;
                break;
            }
        }
    }
    if (!m_sessionArchive && !userDraggingPlot &&
        prepareAcquisitionConfig(true, m_repeatCapture, mode, channels, module, mask, ext, force)) {
        m_acqController->restartFiniteCapture(channels, module, mask, force, ext);
    } else {
        m_acqController->restartFiniteCapture(force);
    }
}

void MainWindow::startAcquisition(bool finite, bool repeat, bool force)
{
    if (!m_comm->isConnected()) {
        statusBar()->showMessage(QStringLiteral("设备未连接"), 4000);
        return;
    }
    if (m_remoteStandaloneActive) {
        showStatusBarWarning(QStringLiteral("设备正在执行物理开关 STA_Coll 脱机录盘，请先停止录盘"), 4000);
        return;
    }

    ch_cfg_t channels{};
    module_cfg_t module{};
    uint32_t mask = 0;
    AcqExtConfig ext{};
    bool archive = archiveEnabled();
    auto mode = archive ? AcquisitionController::DataMode::Smb
                        : AcquisitionController::DataMode::Network;
    if (!prepareAcquisitionConfig(finite, repeat, mode, channels, module, mask, ext, force)) return;
    const double rateHz = selectedSampleRateHz();
    if (rateHz <= 0.0) return;
    if (!finite && m_hasBoardCaps) {
        const quint64 aggBps = quint64(qPopulationCount(mask)) * quint64(qRound64(rateHz)) * 2ULL;
        const double aggMBps = double(aggBps) / (1000.0 * 1000.0);
        constexpr quint64 kHighSpeedContRecommendedBps = 400ULL * 1000ULL * 1000ULL;
        const bool overRecommended = (m_boardCaps.board_id == FRAME_BOARD_ID_WD7104) &&
                                     (aggBps > kHighSpeedContRecommendedBps);
        if (mode == AcquisitionController::DataMode::Network &&
            m_boardCaps.max_direct_rate_bps > 0 &&
            aggBps > m_boardCaps.max_direct_rate_bps) {
            mode = AcquisitionController::DataMode::Smb;
            archive = true;
            const double maxMBps = double(m_boardCaps.max_direct_rate_bps) / (1000.0 * 1000.0);
            const QString msg = overRecommended
                ? QStringLiteral("连续带宽 %1 MB/s，已切高速录盘预览（连录建议 ≤400 MB/s，全速请用触发采集）")
                      .arg(aggMBps, 0, 'f', 1)
                : QStringLiteral("连续带宽 %1 MB/s 超出直传上限 %2 MB/s，已自动切换为高速录盘 + 实时降采样预览")
                      .arg(aggMBps, 0, 'f', 1).arg(maxMBps, 0, 'f', 1);
            appendLog(msg);
            statusBar()->showMessage(msg, 7000);
        } else if (overRecommended) {
            const QString msg = QStringLiteral("当前连续带宽 %1 MB/s，建议 ≤50 MHz×4路；全速请用触发采集")
                .arg(aggMBps, 0, 'f', 1);
            appendLog(msg);
            statusBar()->showMessage(msg, 7000);
        }
    }
    m_stack->setCurrentWidget(m_livePage);
    if (module.trg_mode != FRAME_TRIGGER_SOFTWARE)
        m_plotArea->applyTriggerLevel(m_model->trigLevel());
    if (!finite)
        for (WaveformWidget *plot : m_plotArea->widgets()) plot->followLiveEdge();
    m_receiveRateTimer.invalidate();
    m_latestStreamPoint = 0;
    m_lastRecOverflowCount = 0;
    m_lastRecStatsId = 0;
    m_lastReceivePackets = m_comm->totalPackets();
    m_finiteAcquisition = finite;
    m_singleCapture = finite && !repeat;
    m_sessionArchive = archive;
    m_sessionRecordingMode = m_recordingMode;
    m_repeatCapture = repeat && mode == AcquisitionController::DataMode::Network;
    m_captureViewportPlaced = false;
    m_stopping = false;
    m_reconfigureTimer.stop();
    m_trigWaitHoldoffTimer.stop();
    cancelAutoSetProbe();
    m_repeatHasTriggered = false;
    m_showingTriggerWait = true;
    m_displayedRepeatTrigState.clear();
    m_repeatStatusTimer.invalidate();
    m_lastRepeatStatusMessage.clear();
    m_repeatRoundCount = 0;
    m_statusWarningHoldMs = 0;
    m_statusWarningTimer.invalidate();
    if (auto *plot = m_plotArea->activeWidget()) m_lastLiveTimeScaleMs = plot->timeScaleMs();
    m_running = true;
    m_model->setRunning(true);
    if (m_storageController) m_storageController->setPollingActive(archive);
    if (archive) {
        const int saveChCount = qMax(1, int(qPopulationCount(channels.enable_mask ? channels.enable_mask : mask)));
        const double nominalMBps = double(saveChCount) * rateHz * 2.0 / 1000000.0;
        const quint64 roundPts = finite ? quint64(module.sample_len_k) * 1024ULL : 0ULL;
        resetLiveRecordingBanner(true, nominalMBps, roundPts, saveChCount);
    } else {
        hideLiveRecordingBanner(false);
    }
    if (m_recordingMode) m_paramPanel->setRecordingStatus(archive
        ? QStringLiteral("状态：正在启动记录...\n已存：--  ·  时长：00:00:00")
        : QStringLiteral("状态：正在启动采集...\n已存：--  ·  时长：00:00:00"));
    updateAcquisitionControls();
    statusBar()->showMessage(QStringLiteral("正在下发采集配置"), 3000);
    m_acqController->start(channels, module, mask, mode,
                           quint32(qRound64(rateHz)),
                           repeat, m_cardRange, force, false, ext);
}

void MainWindow::cancelAutoSetProbe()
{
    m_autoSetProbeActive = false;
    m_autoSetProbeWidget = nullptr;
    m_autoSetProbeTimer.stop();
}

void MainWindow::completeAutoSetProbe()
{
    if (!m_autoSetProbeActive) return;
    WaveformWidget *target = m_autoSetProbeWidget ? m_autoSetProbeWidget.data() : activePlot();
    cancelAutoSetProbe();
    if (target && m_model && m_paramPanel && m_stack && m_stack->currentWidget() == m_livePage) {
        autoSetOne(target, m_model, m_paramPanel, false);
    }
}

bool MainWindow::tryStepUpHardwareRangeForClip(int ch)
{
    if (!m_model || ch < 0 || ch >= m_model->numChannels()) return false;
    auto &cd = m_model->channelWritable(ch);
    const double curNom = cd.configuredRangeV > 0.0 ? cd.configuredRangeV : 5.0;

    QVector<double> allowed;
    if (m_hasBoardCaps && m_boardCaps.range_count > 0) {
        const int cnt = qMin<int>(m_boardCaps.range_count, int(FRAME_MAX_BOARD_RANGES));
        for (int i = 0; i < cnt; ++i) {
            const auto &rd = m_boardCaps.ranges[i];
            if (cd.imp50Ohm && !(rd.flags & FRAME_RANGE_FLAG_ALLOW_50OHM)) continue;
            const double nom = double(rd.nominal_uv) / 1e6;
            if (nom > curNom * 1.05) allowed.append(nom);
        }
    } else {
        for (uint8_t code = 1; code <= 12; ++code) {
            if (!(m_deviceRangeMask & (1u << (code - 1u)))) continue;
            const double nom = VoltageConverter::nominalRangeForCode(code);
            if (cd.imp50Ohm && nom > 2.51) continue;
            if (nom > curNom * 1.05) allowed.append(nom);
        }
    }
    if (allowed.isEmpty()) return false;
    std::sort(allowed.begin(), allowed.end());

    // Step up by at least ~2x (or to max allowed range) so clipping clears in one hop
    double chosen = allowed.last();
    for (double nom : allowed) {
        if (nom >= curNom * 1.9) {
            chosen = nom;
            break;
        }
    }
    cd.configuredRangeV = chosen;
    cd.rangeVpp = VoltageConverter::effectiveRange(chosen, m_cardRange);
    if (m_channelSidebar) m_channelSidebar->syncFromModel();
    return true;
}

void MainWindow::autoSet()
{
    WaveformWidget *w = activePlot();
    WaveformModel *model = currentModel();
    ParameterPanel *panel = currentParamPanel();
    if (w && model && panel) autoSetOne(w, model, panel, true);
}

void MainWindow::autoSetOne(WaveformWidget *w, WaveformModel *model, ParameterPanel *panel, bool allowProbe)
{
    if (!w || !model || !panel) return;
    cancelAutoSetProbe();

    const auto channels = (w->replayRecord() != nullptr)
        ? w->selectedChannels() : displayedChannelsForPlot(model, w);
    if (channels.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("请为当前屏选择显示通道"), 3000);
        return;
    }

    // 退出双视窗放大，确保自动设置后直接展示完整主视窗
    if (w->zoomEnabled()) w->setZoomEnabled(false);

    const int focusCh = channels.contains(w->focusChannel()) ? w->focusChannel() : channels.first();
    const quint64 gen = ++m_autoSetGeneration;

    // 准备后台 DSP 分析输入（只做 O(1) 原始 qint16 隐式共享快照或视窗采样，绝不在 UI 线程跑重型调理/FFT）
    struct ChAutoInput {
        int ch = 0;
        double rate = 0.0;
        double rangeV = 5.0;
        bool bucketed = false;
        bool hasPreAnalysis = false;
        AutosetAnalysis preAnalysis;
        QVector<double> phys;
        QVector<qint16> raw;
        int rawOffset = 0;
        int rawCount = 0;
        ChannelConditionParams cparams;
        AcqProcessMode procMode = AcqProcessMode::Sample;
    };

    QVector<ChAutoInput> inputs;
    inputs.reserve(channels.size());
    const bool isSmbReplay = (w->replayRecord() != nullptr);
    double recordRate = 0.0;
    double recordDurMs = 0.0;

    if (const auto *record = w->replayRecord()) {
        recordRate = double(record->info.sampleRate);
        recordDurMs = (recordRate > 0.0) ? (double(record->totalPoints) * 1000.0 / recordRate) : 0.0;
        for (int ch : channels) {
            ChAutoInput in;
            in.ch = ch;
            const ChannelData &cd = model->channel(ch);
            double visRate = 0.0;
            bool bucketed = false;
            in.phys = w->visibleRecordPhysicalSamples(ch, 32768, &visRate, &bucketed);
            in.rate = (visRate > 0.0) ? visRate : recordRate;
            in.bucketed = bucketed;
            in.rangeV = VoltageConverter::nominalRangeForCode(record->info.rangeCodes[size_t(ch)])
                        * (cd.probe > 0.0 ? cd.probe : 1.0);
            if (in.phys.size() < 8 && m_recordPanel) {
                const auto data = m_recordPanel->channelMeasurement(ch);
                if (data.points > 0) {
                    const double gain = (cd.probe > 0.0 ? cd.probe : 1.0) * (cd.inverted ? -1.0 : 1.0);
                    const double scale = record->info.channelScaleVPerLsb(ch) * gain;
                    const double offset = record->info.channelOffsetV(ch) * gain;
                    const quint64 statN = data.statPoints ? data.statPoints : data.points;
                    auto &a = in.preAnalysis;
                    a.valid = true;
                    a.minV = qMin(data.minimum * scale, data.maximum * scale) + offset;
                    a.maxV = qMax(data.minimum * scale, data.maximum * scale) + offset;
                    a.meanV = (double(data.sum) / double(statN)) * scale + offset;
                    a.midV = 0.5 * (a.minV + a.maxV);
                    a.vpp = a.maxV - a.minV;
                    in.hasPreAnalysis = true;
                }
            }
            inputs.append(std::move(in));
        }
    } else {
        const auto &completed = model->completedCapture();
        const AcqProcessMode procMode = model->acqProcessMode();
        constexpr int kMaxAutosetPoints = 2097152;
        for (int ch : channels) {
            ChAutoInput in;
            in.ch = ch;
            in.procMode = procMode;
            const ChannelData &cd = model->channel(ch);
            const double probe = (cd.probe > 0.0) ? cd.probe : 1.0;
            in.rangeV = (cd.rangeVpp > 0.0 ? cd.rangeVpp : cd.configuredRangeV) * probe;
            if (completed.received && (completed.mask & (1u << ch))) {
                in.rate = completed.sampleRate > 0 ? double(completed.sampleRate) : cd.sampleRate;
                if (!cd.processedSamples.isEmpty()) {
                    const int n = cd.processedSamples.size();
                    in.phys = (n > kMaxAutosetPoints) ? cd.processedSamples.mid(n - kMaxAutosetPoints) : cd.processedSamples;
                } else if (!cd.samples.isEmpty()) {
                    const int avail = qMin(completed.points, cd.samples.size());
                    const int take = qMin(avail, kMaxAutosetPoints);
                    in.raw = cd.samples; // O(1) 隐式共享
                    in.rawOffset = avail - take;
                    in.rawCount = take;
                    in.cparams = cd.conditionParams((completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
                    in.cparams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
                    in.cparams.cardRange = completed.cardRange;
                }
            } else {
                in.rate = cd.sampleRate;
                in.cparams = cd.conditionParams(cd.hwAcCoupled);
                if (!cd.offlineData && cd.ring && cd.ring->available() > 0) {
                    const quint32 count = qMin(cd.ring->available(), quint32(1048576));
                    in.raw.resize(int(count));
                    in.raw.resize(int(cd.ring->readWindowBack(in.raw.data(), count)));
                    in.rawOffset = 0;
                    in.rawCount = in.raw.size();
                } else if (!cd.samples.isEmpty()) {
                    const int take = qMin(cd.samples.size(), kMaxAutosetPoints);
                    in.raw = cd.samples; // O(1) 隐式共享
                    in.rawOffset = cd.samples.size() - take;
                    in.rawCount = take;
                }
            }
            inputs.append(std::move(in));
        }
    }

    QPointer<WaveformWidget> wPtr(w);
    QPointer<WaveformModel> mPtr(model);
    QPointer<ParameterPanel> pPtr(panel);
    m_autoSetWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::computePool(),
        [gen, wPtr, mPtr, pPtr, allowProbe, isSmbReplay, recordRate, recordDurMs,
         channels, focusCh, inputs]() -> AutoSetWorkerResult {
            AutoSetWorkerResult out;
            out.generation = gen;
            out.widget = wPtr;
            out.model = mPtr;
            out.panel = pPtr;
            out.allowProbe = allowProbe;
            out.isSmbReplay = isSmbReplay;
            out.recordRate = recordRate;
            out.recordDurMs = recordDurMs;
            out.channels = channels;
            out.focusCh = focusCh;
            out.analyses.resize(inputs.size());
            out.chRates.resize(inputs.size());

            auto runOne = [&](int i) {
                const auto &in = inputs.at(i);
                out.chRates[i] = in.rate;
                if (in.hasPreAnalysis) {
                    out.analyses[i] = in.preAnalysis;
                    return;
                }
                QVector<double> phys = in.phys;
                if (phys.isEmpty() && in.rawCount > 0 && in.rawOffset >= 0 &&
                    in.rawOffset + in.rawCount <= in.raw.size()) {
                    phys = ScopeDsp::conditionSamples(in.raw.constData() + in.rawOffset,
                                                      in.rawCount, in.cparams);
                    if (in.procMode == AcqProcessMode::HiRes) {
                        const int boxW = qBound(4, phys.size() / 400, 16);
                        phys = ScopeDsp::applyHiRes(phys, boxW);
                    }
                }
                const int minPts = isSmbReplay ? 8 : 4;
                if (phys.size() < minPts) return;
                out.analyses[i] = ScopeDsp::analyzeForAutoset(phys, in.rate, in.rangeV);
                if (isSmbReplay && in.bucketed) {
                    out.analyses[i].hasPeriodic = false;
                    out.analyses[i].freqHz = 0.0;
                }
            };
            const int nIn = inputs.size();
            const int workers = (nIn >= 2) ? qMin(nIn, qBound(1, QThread::idealThreadCount() / 2, 4)) : 1;
            if (workers <= 1) {
                for (int i = 0; i < nIn; ++i) runOne(i);
            } else {
                std::atomic<int> nextIdx{0};
                std::vector<std::thread> threads;
                threads.reserve(size_t(workers - 1));
                for (int t = 0; t < workers - 1; ++t) {
                    threads.emplace_back([&]() {
                        for (;;) {
                            const int idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                            if (idx >= nIn) break;
                            runOne(idx);
                        }
                    });
                }
                for (;;) {
                    const int idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= nIn) break;
                    runOne(idx);
                }
                for (auto &th : threads) th.join();
            }
            return out;
        }));
}

void MainWindow::applyAutoSetWorkerResult()
{
    const AutoSetWorkerResult res = m_autoSetWatcher.result();
    if (res.generation != m_autoSetGeneration) return;
    WaveformWidget *w = res.widget.data();
    WaveformModel *model = res.model.data();
    ParameterPanel *panel = res.panel.data();
    if (!w || !model || !panel || res.channels.isEmpty()) return;

    const auto &channels = res.channels;
    const auto &analyses = res.analyses;
    const auto &chRates = res.chRates;
    const int focusCh = res.focusCh;
    const bool allowProbe = res.allowProbe;
    const bool live = (model == m_model) && (w->replayRecord() == nullptr);

    // 垂直多通道堆叠分布参数（8 格垂直网格 [-4, +4]）
    auto channelStackLayout = [](int count, int idx, double &outTargetDivs, double &outCenterDiv) {
        if (count <= 1) {
            outTargetDivs = 4.8;
            outCenterDiv = 0.0;
        } else if (count == 2) {
            outTargetDivs = 2.8;
            outCenterDiv = (idx == 0) ? 2.0 : -2.0;
        } else if (count == 3) {
            outTargetDivs = 2.0;
            outCenterDiv = (idx == 0) ? 2.5 : (idx == 1 ? 0.0 : -2.5);
        } else if (count == 4) {
            static const double kPos4[4] = {3.0, 1.0, -1.0, -3.0};
            outTargetDivs = 1.6;
            outCenterDiv = kPos4[idx];
        } else {
            outTargetDivs = qMax(0.8, 6.4 / double(count));
            outCenterDiv = 3.2 - (6.4 * double(idx) / double(count - 1));
        }
    };

    // ---- 1. 共享/回放记录模式自动量程 ----
    if (res.isSmbReplay) {
        const auto *record = w->replayRecord();
        if (!record) return;
        const double recordDurMs = res.recordDurMs;
        int bestIdx = -1;
        double bestScore = -1.0;
        double unionMin = std::numeric_limits<double>::max();
        double unionMax = std::numeric_limits<double>::lowest();
        bool haveUnion = false;

        for (int i = 0; i < channels.size(); ++i) {
            if (!analyses[i].valid) continue;
            const int ch = channels.at(i);
            unionMin = qMin(unionMin, analyses[i].minV);
            unionMax = qMax(unionMax, analyses[i].maxV);
            haveUnion = true;
            if (analyses[i].hasPeriodic) {
                const double score = analyses[i].qualityScore * ((ch == focusCh) ? 1.25 : 1.0);
                if (score > bestScore) {
                    bestScore = score;
                    bestIdx = i;
                }
            }
        }

        const int refIdx = (bestIdx >= 0) ? bestIdx : qMax(0, channels.indexOf(focusCh));
        const int refCh = channels.at(refIdx);
        double refVdiv = 1.0;

        if (w->perChannelVertical()) {
            for (int i = 0; i < channels.size(); ++i) {
                const int ch = channels.at(i);
                const auto &a = analyses[i];
                double targetDivs = 4.8, centerDiv = 0.0;
                channelStackLayout(channels.size(), i, targetDivs, centerDiv);
                double vdiv = 1.0;
                double off = centerDiv * vdiv;
                if (a.valid) {
                    const double nominalRange = VoltageConverter::nominalRangeForCode(
                        record->info.rangeCodes[size_t(ch)]) * qMax(1e-6, model->channel(ch).probe);
                    const double span = a.hasPeriodic
                        ? qMax(1e-3, a.vpp)
                        : qMax(a.vpp, qMax(nominalRange * 0.2, std::fabs(a.meanV) * 0.4));
                    vdiv = ScopeDsp::snapAutosetVerticalScale(qMax(1e-3, span), targetDivs);
                    off = centerDiv * vdiv - a.midV;
                }
                model->setChannelDisplayScale(ch, vdiv);
                model->setChannelDisplayOffset(ch, off);
                if (i == refIdx) refVdiv = vdiv;
            }
            w->setFocusChannel(refCh);
        } else if (haveUnion) {
            refVdiv = ScopeDsp::snapAutosetVerticalScale(qMax(1e-3, unionMax - unionMin), 5.0);
            w->setVerticalScale(refVdiv);
            w->setVerticalOffsetV(0.5 * (unionMin + unionMax));
        }

        QString timeInfo;
        if (bestIdx >= 0 && analyses[bestIdx].freqHz > 0.0 && recordDurMs > 0.0) {
            double tdiv = ScopeDsp::snapAutosetTimeScaleMs(
                1000.0 / analyses[bestIdx].freqHz, chRates[bestIdx], 3.0);
            const double maxTdiv = qMax(0.00001, recordDurMs / 10.0);
            if (tdiv > maxTdiv) tdiv = maxTdiv;
            w->setTimeScaleMs(tdiv);
            timeInfo = QStringLiteral("  %1/div (%2)")
                .arg(ScopeDsp::formatSiValue(tdiv * 1e-3, QStringLiteral("s"), 3),
                     ScopeDsp::formatSiValue(analyses[bestIdx].freqHz, QStringLiteral("Hz"), 3));
        }

        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        refreshScopeSummary();
        const auto &refCd = model->channel(refCh);
        const QString multiTag = (channels.size() > 1)
            ? QStringLiteral("（%1 路已自适应）").arg(channels.size()) : QString();
        statusBar()->showMessage(
            QStringLiteral("自动量程：%1  %2 %3/div%4%5")
                .arg(refCd.displayName(refCh))
                .arg(refVdiv).arg(refCd.unit, timeInfo, multiTag), 3500);
        return;
    }

    // ---- 2. 实时示波 / 本地离线文件回放：汇总后台 DSP 分析结果 ----
    int bestPeriodicIdx = -1;
    double bestScore = -1.0;
    double maxSpanMs = 0.0;
    double unionMin = std::numeric_limits<double>::max();
    double unionMax = std::numeric_limits<double>::lowest();
    bool anyValid = false;
    bool anyClipped = false;
    QStringList clippedNames;

    for (int i = 0; i < channels.size(); ++i) {
        if (!analyses[i].valid) continue;
        const int ch = channels.at(i);
        const ChannelData &cd = model->channel(ch);
        anyValid = true;
        maxSpanMs = qMax(maxSpanMs, analyses[i].spanMs);
        unionMin = qMin(unionMin, analyses[i].minV);
        unionMax = qMax(unionMax, analyses[i].maxV);
        if (analyses[i].clipped) {
            anyClipped = true;
            clippedNames << cd.displayName(ch);
        }
        if (analyses[i].hasPeriodic) {
            const double score = analyses[i].qualityScore * ((ch == focusCh) ? 1.25 : 1.0);
            if (score > bestScore) {
                bestScore = score;
                bestPeriodicIdx = i;
            }
        }
    }

    // ---- 3. 两阶段智能探测（实时示波模式：解决“等待触发无数据”、“原时基太窄抓不到低频周期”或“硬件量程削顶”） ----
    const bool canProbeNow = live && allowProbe && canLiveReconfigure() && !m_recordingMode &&
                             (!m_singleCapture || (m_acqController && m_acqController->canPreemptSingleShot()));
    if (canProbeNow) {
        bool needProbe = false;
        if (!anyValid) {
            // 正在运行但卡在等待触发（尚无数据）：立刻发一帧无条件软件触发探测快照
            if (m_finiteAcquisition && w->timeScaleMs() < 0.2) {
                w->setTimeScaleMs(0.5);
                w->resetHorizontalPositionToReference();
            }
            needProbe = true;
        }
        if (anyClipped) {
            for (int i = 0; i < channels.size(); ++i) {
                if (analyses[i].clipped && tryStepUpHardwareRangeForClip(channels.at(i))) {
                    needProbe = true;
                }
            }
        }
        if (anyValid && bestPeriodicIdx < 0 && m_finiteAcquisition && maxSpanMs < 20.0) {
            const double selRate = selectedSampleRateHz();
            if (selRate > 0.0) {
                quint32 visMask = 0;
                for (int ch : channels) visMask |= (1u << ch);
                const int maxUnits = maximumCaptureUnits(visMask);
                const int repeatCap = scopeRepeatCapUnits();
                const int capUnits = qMin(maxUnits, repeatCap > 0 ? qMin(repeatCap, 2048) : 2048);
                const double probeSpanMs = double(qMax(1, capUnits)) * 1024.0 * 1000.0 / selRate;
                if (probeSpanMs >= maxSpanMs * 2.0 && probeSpanMs >= 2.0) {
                    const double probeTdiv = qMin(20.0,
                        ScopeDsp::snapAutosetTimeScaleMs(probeSpanMs * 0.85, selRate, 1.0));
                    w->setTimeScaleMs(probeTdiv);
                    w->resetHorizontalPositionToReference();
                    needProbe = true;
                }
            }
        }
        if (needProbe) {
            m_autoSetProbeActive = true;
            m_autoSetProbeWidget = w;
            m_autoSetProbeTimer.start(1800);
            m_captureViewportPlaced = false;
            m_reconfigureTimer.stop();
            if (m_finiteAcquisition) {
                applyLiveReconfigure();
            } else {
                scheduleLiveReconfigure(20);
            }
            statusBar()->showMessage(QStringLiteral("自动设置：正在自动探测信号并优化量程/时基..."), 2000);
            return;
        }
    }

    // 若完全没有采样数据，恢复干净的默认视图
    if (!anyValid) {
        w->setTimeOffsetMs(0.0);
        for (int i = 0; i < channels.size(); ++i) {
            double td = 4.8, cdv = 0.0;
            channelStackLayout(channels.size(), i, td, cdv);
            model->setChannelDisplayScale(channels.at(i), 1.0);
            model->setChannelDisplayOffset(channels.at(i), cdv);
        }
        w->setVerticalOffsetV(0.0);
        w->setTimeScaleMs(0.5);
        w->setVerticalScale(1.0);
        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        statusBar()->showMessage(QStringLiteral("自动设置：当前无波形数据，已恢复默认视图"), 3000);
        return;
    }

    // ---- 4. 选定主通道（优先选周期信号最强通道，焦点通道自带加权） ----
    const int refIdx = (bestPeriodicIdx >= 0) ? bestPeriodicIdx : qMax(0, channels.indexOf(focusCh));
    const int refCh = channels.at(refIdx);
    const auto &refAnalysis = analyses[refIdx];
    const auto &refCd = model->channel(refCh);
    const double refRate = chRates[refIdx] > 0.0 ? chRates[refIdx] : refCd.sampleRate;

    // ---- 5. 垂直缩放与多通道智能不重叠排布 ----
    double refVdiv = 1.0;
    if (w->perChannelVertical()) {
        for (int i = 0; i < channels.size(); ++i) {
            const int ch = channels.at(i);
            const auto &cd = model->channel(ch);
            const auto &a = analyses[i];
            double targetDivs = 4.8, centerDiv = 0.0;
            channelStackLayout(channels.size(), i, targetDivs, centerDiv);
            double vdiv = 1.0;
            double off = centerDiv * vdiv;
            if (a.valid) {
                const double probe = (cd.probe > 0.0) ? cd.probe : 1.0;
                const double nomRange = (cd.configuredRangeV > 0.0 ? cd.configuredRangeV : 5.0) * probe;
                if (a.hasPeriodic) {
                    vdiv = ScopeDsp::snapAutosetVerticalScale(qMax(1e-3, a.vpp), targetDivs);
                    off = centerDiv * vdiv - a.midV;
                } else {
                    // 纯直流/无信号：避免缩进毫伏级本底噪声
                    const double dcScaleRef = qMax(a.vpp * 2.0,
                        qMax(nomRange * 0.25, std::fabs(a.meanV) * 0.6));
                    vdiv = ScopeDsp::snapAutosetVerticalScale(qMax(0.05, dcScaleRef), targetDivs);
                    off = centerDiv * vdiv - a.meanV;
                }
            }
            model->setChannelDisplayScale(ch, vdiv);
            model->setChannelDisplayOffset(ch, off);
            if (i == refIdx) refVdiv = vdiv;
        }
        w->setFocusChannel(refCh);
        if (live && m_channelSidebar) m_channelSidebar->setSelectedChannel(refCh);
    } else {
        const double span = qMax(1e-3, unionMax - unionMin);
        refVdiv = ScopeDsp::snapAutosetVerticalScale(span, 5.0);
        w->setVerticalScale(refVdiv);
        w->setVerticalOffsetV(0.5 * (unionMin + unionMax));
    }

    // ---- 6. 水平时基计算（有周期显示 ~3 个周期；纯直流保持合理时基） ----
    double tdiv = w->timeScaleMs();
    if (refAnalysis.hasPeriodic && refAnalysis.freqHz > 0.0) {
        tdiv = ScopeDsp::snapAutosetTimeScaleMs(1000.0 / refAnalysis.freqHz, refRate, 3.0);
    } else if (tdiv < 0.02 || tdiv > 50.0) {
        const double fallbackPeriodMs = (refRate > 0.0) ? qBound(0.5, 50000.0 / refRate, 10.0) : 1.0;
        tdiv = ScopeDsp::snapAutosetTimeScaleMs(fallbackPeriodMs, refRate, 1.0);
    }
    w->setTimeScaleMs(tdiv);
    if (PlotArea *area = currentPlotArea()) {
        if (isScopeAll()) {
            broadcastWidgetState(w);
        } else if (m_timeLinkedAreas.contains(area)) {
            for (WaveformWidget *sibling : area->widgets()) {
                if (sibling && sibling != w) sibling->setTimeScaleMs(tdiv);
            }
        }
    }

    // ---- 7. 触发源、触发模式与 50% 抗过冲触发电平锁定 ----
    const bool canEditTrigger = !live || !m_running || !m_sessionArchive;
    double appliedTrigV = model->trigLevel();
    if (canEditTrigger) {
        const double probe = (refCd.probe > 0.0) ? refCd.probe : 1.0;
        const double maxSafeTrig = qMax(0.01, refCd.configuredRangeV * probe * 0.95);
        double targetTrig = refAnalysis.hasPeriodic ? refAnalysis.trigLevelV : refAnalysis.midV;
        targetTrig = std::round(targetTrig * 10000.0) / 10000.0;
        targetTrig = qBound(-maxSafeTrig, targetTrig, maxSafeTrig);
        appliedTrigV = targetTrig;

        const bool validTrigCh = (!live || refCh < m_deviceAnalogChannels);
        if (refAnalysis.hasPeriodic && validTrigCh) {
            model->setTrigSource(refCh);
            if (model->trigMode() != TrigMode::Channel) {
                model->setTrigMode(TrigMode::Channel);
            }
            if (model->trigEdge() != TrigEdge::Rising && model->trigEdge() != TrigEdge::Falling) {
                model->setTrigEdge(TrigEdge::Rising);
            }
        } else if (live && m_comm && m_comm->supportsAutoForce() && !m_recordingMode) {
            m_scopeAutoTrigger = true;
            m_scopeTriggerPolicyChosen = true;
        }

        model->setTrigLevel(appliedTrigV);
        if (live) m_plotArea->applyTriggerLevel(appliedTrigV);
        else if (panel->scopeAll()) m_replayPlotArea->applyTriggerLevel(appliedTrigV);
        else w->setTriggerLevel(appliedTrigV);
        panel->syncTriggerUi(static_cast<int>(model->trigMode()), model->trigSource(),
                             static_cast<int>(model->trigEdge()), appliedTrigV);
    }

    if (live) {
        w->resetHorizontalPositionToReference();
        if (m_autoRollEnabled && !m_recordingMode) {
            const bool rollNow = !triggeredAcquisition();
            for (WaveformWidget *p : m_plotArea->widgets()) p->setRollActive(rollNow);
        }
    } else {
        w->resetHorizontalPositionToZero();
    }
    if (!model->completedCapture().received && !model->capturePreview().received)
        w->setTimeOffsetMs(0.0);

    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    refreshQuickBarTriggerUi();
    refreshScopeSummary();
    if (live) {
        updateAcquisitionControls();
        updateTriggerControls();
        m_captureViewportPlaced = false;
        if (canLiveReconfigure()) scheduleLiveReconfigure(30);
    }

    // ---- 8. 清晰的状态栏结果反馈 ----
    const QString tdivStr = ScopeDsp::formatSiValue(tdiv * 1e-3, QStringLiteral("s"), 3);
    const QString multiTag = (channels.size() > 1)
        ? QStringLiteral("（%1 路已自适应）").arg(channels.size()) : QString();
    const QString clipWarn = anyClipped
        ? QStringLiteral(" ⚠ %1 触顶（50Ω或已达最大量程）").arg(clippedNames.join(QStringLiteral("/")))
        : QString();

    if (refAnalysis.hasPeriodic) {
        const QString edgeGlyph = (model->trigEdge() == TrigEdge::Falling) ? QStringLiteral("↓") : QStringLiteral("↑");
        statusBar()->showMessage(
            QStringLiteral("自动设置：%1 (%2) · %3/div · %4 %5/div · 触发 %6%7 %8 %5%9%10")
                .arg(refCd.displayName(refCh),
                     ScopeDsp::formatSiValue(refAnalysis.freqHz, QStringLiteral("Hz"), 3),
                     tdivStr)
                .arg(refVdiv).arg(refCd.unit,
                                  model->channel(model->trigSource()).displayName(model->trigSource()),
                                  edgeGlyph)
                .arg(appliedTrigV, 0, 'f', 3)
                .arg(multiTag, clipWarn), 4000);
    } else {
        statusBar()->showMessage(
            QStringLiteral("自动设置：%1 (直流 %2 %3) · %4/div · %5 %3/div%6%7")
                .arg(refCd.displayName(refCh))
                .arg(refAnalysis.meanV, 0, 'f', 3)
                .arg(refCd.unit, tdivStr)
                .arg(refVdiv)
                .arg(multiTag, clipWarn), 4000);
    }
}

QJsonObject MainWindow::exportStateToJson() const
{
    QJsonObject root;
    root.insert(QStringLiteral("version"), 4);
    root.insert(QStringLiteral("sampleRateIndex"), m_sampleRateCombo ? m_sampleRateCombo->currentIndex() : 0);
    root.insert(QStringLiteral("sampleRateHz"), selectedSampleRateHz());
    root.insert(QStringLiteral("scopeMemoryDepthUnits"),
                m_memDepthCombo ? m_memDepthCombo->currentData().toInt() : 0);
    root.insert(QStringLiteral("scopeTriggerPosPercent"), selectedScopeTrigPosPercent());
    root.insert(QStringLiteral("splitMode"), m_plotArea ? int(m_plotArea->mode()) : 0);
    root.insert(QStringLiteral("timeScaleMs"), activeTimeScaleMs());
    root.insert(QStringLiteral("captureDurationMs"), m_captureDuration ? m_captureDuration->value() : 10.0);
    root.insert(QStringLiteral("triggerOffsetMs"), m_triggerOffset ? m_triggerOffset->value() : 0.0);
    root.insert(QStringLiteral("autoRoll"), m_autoRollEnabled);
    root.insert(QStringLiteral("displayTimeZone"), displayTimeZoneSettingId());
    root.insert(QStringLiteral("measureVisible"), m_measureVisible);
    root.insert(QStringLiteral("cursorPanelVisible"), !m_cursorDock->isHidden());
    root.insert(QStringLiteral("statsEnabled"), m_measurePanel && m_measurePanel->statsEnabled());
    if (m_measurePanel) {
        root.insert(QStringLiteral("measureMode"), int(m_measurePanel->tableMode()));
        root.insert(QStringLiteral("measureFollowLastCursor"), m_measurePanel->followLastCursor());
        root.insert(QStringLiteral("measureSingleCursorGroup"), m_measurePanel->preferredSingleCursor().groupId);
        root.insert(QStringLiteral("measureSingleCursorId"), m_measurePanel->preferredSingleCursor().cursorId);
        root.insert(QStringLiteral("measurePairStartGroup"), m_measurePanel->preferredStartCursor().groupId);
        root.insert(QStringLiteral("measurePairStartId"), m_measurePanel->preferredStartCursor().cursorId);
        root.insert(QStringLiteral("measurePairEndGroup"), m_measurePanel->preferredEndCursor().groupId);
        root.insert(QStringLiteral("measurePairEndId"), m_measurePanel->preferredEndCursor().cursorId);
    }

    QJsonArray metricsArr;
    if (m_measurePanel) {
        for (MeasureMetric m : m_measurePanel->enabledMetrics())
            metricsArr.append(int(m));
    }
    root.insert(QStringLiteral("enabledMetrics"), metricsArr);

    if (WaveformWidget *w = m_plotArea ? m_plotArea->activeWidget() : nullptr) {
        root.insert(QStringLiteral("activeChannelMask"), double(w->channelMask()));
        root.insert(QStringLiteral("focusChannel"), w->focusChannel());
        root.insert(QStringLiteral("perChannelVertical"), w->perChannelVertical());
        root.insert(QStringLiteral("traceRenderMode"), int(w->traceRenderMode()));
        root.insert(QStringLiteral("persistenceMs"), w->persistenceMs());
        root.insert(QStringLiteral("xyEnabled"), w->xyEnabled());
        root.insert(QStringLiteral("xyChX"), w->xyChannelX());
        root.insert(QStringLiteral("xyChY"), w->xyChannelY());
        root.insert(QStringLiteral("cursors"), WorkspacePresetIo::cursorStateToJson(w->cursorState()));
    }

    QJsonObject trig;
    trig.insert(QStringLiteral("mode"), int(m_model->trigMode()));
    trig.insert(QStringLiteral("source"), m_model->trigSource());
    trig.insert(QStringLiteral("edge"), int(m_model->trigEdge()));
    trig.insert(QStringLiteral("level"), m_model->trigLevel());
    trig.insert(QStringLiteral("pulseMinUs"), m_model->pulseMinUs());
    trig.insert(QStringLiteral("pulseMaxUs"), m_model->pulseMaxUs());
    trig.insert(QStringLiteral("holdoffMs"), m_model->trigHoldoffMs());
    trig.insert(QStringLiteral("autoPolicy"), m_scopeAutoTrigger);
    root.insert(QStringLiteral("trigger"), trig);

    root.insert(QStringLiteral("acqProcessMode"), int(m_model->acqProcessMode()));
    root.insert(QStringLiteral("averageCount"), m_model->averageCount());
    root.insert(QStringLiteral("math"), WorkspacePresetIo::mathConfigToJson(m_model->mathConfig()));
    root.insert(QStringLiteral("fft"), WorkspacePresetIo::fftConfigToJson(m_model->fftConfig()));
    if (m_eyePanel)
        root.insert(QStringLiteral("eyeDiagram"), WorkspacePresetIo::eyeDiagramConfigToJson(m_eyePanel->config()));
    root.insert(QStringLiteral("serialDecode"),
                WorkspacePresetIo::serialConfigToJson(serialConfig(), m_protocolVisible));
    root.insert(QStringLiteral("spiDecode"),
                WorkspacePresetIo::spiConfigToJson(spiConfig()));
    root.insert(QStringLiteral("activeDecodeBus"),
                (m_reservedDecodeBus == DecodeBus::Spi) ? QStringLiteral("spi") : QStringLiteral("serial"));

    QJsonArray chArr;
    for (int ch = 0; ch < m_model->numChannels(); ++ch)
        chArr.append(WorkspacePresetIo::channelToJson(m_model->channel(ch)));
    root.insert(QStringLiteral("channels"), chArr);
    return root;
}

void MainWindow::applyStateFromJson(const QJsonObject &root)
{
    if (root.isEmpty()) return;
    if (root.contains(QStringLiteral("channels"))) {
        const QJsonArray arr = root.value(QStringLiteral("channels")).toArray();
        for (int ch = 0; ch < qMin(arr.size(), m_model->numChannels()); ++ch) {
            WorkspacePresetIo::applyChannelFromJson(
                arr.at(ch).toObject(), m_model->channelWritable(ch), ch, !m_running);
        }
    }

    if (!m_running && m_sampleRateCombo && m_sampleRateCombo->count() > 0) {
        const QSignalBlocker block(m_sampleRateCombo);
        int sr = -1;
        if (root.contains(QStringLiteral("sampleRateHz"))) {
            const double targetHz = root.value(QStringLiteral("sampleRateHz")).toDouble(0.0);
            if (targetHz > 0.0) {
                for (int i = 0; i < m_sampleRateCombo->count(); ++i) {
                    if (std::fabs(m_sampleRateCombo->itemData(i, Qt::UserRole).toDouble() - targetHz) < 0.5) {
                        sr = i;
                        break;
                    }
                }
            }
        }
        if (sr < 0 && root.contains(QStringLiteral("sampleRateIndex")))
            sr = qBound(0, root.value(QStringLiteral("sampleRateIndex")).toInt(0), m_sampleRateCombo->count() - 1);
        if (sr >= 0) m_sampleRateCombo->setCurrentIndex(sr);
    }
    if (!m_running && m_memDepthCombo) {
        const QSignalBlocker blockMem(m_memDepthCombo);
        const int targetUnits = root.value(QStringLiteral("scopeMemoryDepthUnits")).toInt(0);
        const int foundIdx = m_memDepthCombo->findData(targetUnits);
        m_memDepthCombo->setCurrentIndex(foundIdx >= 0 ? foundIdx : 0);
    }
    if (m_trigPosCombo) {
        const QSignalBlocker blockTrigPos(m_trigPosCombo);
        const int targetPct = root.value(QStringLiteral("scopeTriggerPosPercent")).toInt(50);
        const int foundPosIdx = m_trigPosCombo->findData(targetPct);
        m_trigPosCombo->setCurrentIndex(foundPosIdx >= 0 ? foundPosIdx : 1);
    }

    if (root.contains(QStringLiteral("splitMode"))) {
        const int sm = qBound(0, root.value(QStringLiteral("splitMode")).toInt(0), 4);
        m_plotArea->setMode(static_cast<PlotArea::Mode>(sm));
    }

    const int cfgVer = root.value(QStringLiteral("version")).toInt(3);
    const double tScale = qBound(0.00001, root.value(QStringLiteral("timeScaleMs")).toDouble(0.05), 100000.0);
    m_autoRollEnabled = (cfgVer >= 4) ? root.value(QStringLiteral("autoRoll")).toBool(false) : false;
    if (root.contains(QStringLiteral("displayTimeZone"))) {
        applyDisplayTimeZone(root.value(QStringLiteral("displayTimeZone")).toString(), false, false);
    }
    {
        const QSignalBlocker b2(m_captureDuration);
        const QSignalBlocker b3(m_triggerOffset);
        const double durVal = root.value(QStringLiteral("captureDurationMs")).toDouble(10.0);
        const double offVal = root.value(QStringLiteral("triggerOffsetMs")).toDouble(0.0);
        if (durVal > m_captureDuration->maximum()) m_captureDuration->setMaximum(durVal);
        if (offVal < m_triggerOffset->minimum()) m_triggerOffset->setMinimum(offVal);
        if (offVal > m_triggerOffset->maximum()) m_triggerOffset->setMaximum(offVal);
        m_captureDuration->setValue(durVal);
        m_triggerOffset->setValue(offVal);
    }

    m_plotArea->applyTimeScale(tScale);
    syncTriggerReferenceToPlots(true);
    updateCaptureTiming();
    const int rawPersistMs = root.value(QStringLiteral("persistenceMs")).toInt(0);
    int normPersistMs = 0;
    if (rawPersistMs < 0) {
        normPersistMs = -1;
    } else if (rawPersistMs > 0) {
        static const int kPresets[] = {500, 2000, 5000};
        normPersistMs = kPresets[0];
        int bestDiff = std::abs(rawPersistMs - kPresets[0]);
        for (int preset : kPresets) {
            const int diff = std::abs(rawPersistMs - preset);
            if (diff < bestDiff) {
                bestDiff = diff;
                normPersistMs = preset;
            }
        }
    }
    for (WaveformWidget *pw : m_plotArea->widgets())
        pw->setPersistenceMs(normPersistMs);
    if (auto *w = m_plotArea->activeWidget()) {
        w->resetHorizontalPositionToReference();
        if (root.contains(QStringLiteral("activeChannelMask")))
            w->setChannelMask(static_cast<quint32>(root.value(QStringLiteral("activeChannelMask")).toDouble(1.0)));
        w->setFocusChannel(root.value(QStringLiteral("focusChannel")).toInt(0));
        w->setPerChannelVertical(root.value(QStringLiteral("perChannelVertical")).toBool(true));
        w->setTraceRenderMode(static_cast<TraceRenderMode>(
            qBound(0, root.value(QStringLiteral("traceRenderMode")).toInt(0), 2)));
        w->setXyMode(root.value(QStringLiteral("xyEnabled")).toBool(false),
                     root.value(QStringLiteral("xyChX")).toInt(0),
                     root.value(QStringLiteral("xyChY")).toInt(1));
        if (root.contains(QStringLiteral("cursors")))
            w->setCursorState(WorkspacePresetIo::cursorStateFromJson(root.value(QStringLiteral("cursors")).toObject()));
        else
            w->setCursorState(CursorWorkspaceState::makeDefault());
        w->setRollActive(!triggeredAcquisition() && !m_recordingMode);
        m_channelSidebar->setPerChannelVerticalEnabled(w->perChannelVertical());
        m_channelSidebar->setSelectedChannel(w->focusChannel());
    }

    const QJsonObject trig = root.value(QStringLiteral("trigger")).toObject();
    if (!trig.isEmpty()) {
        m_model->setTrigMode(static_cast<TrigMode>(qBound(0, trig.value(QStringLiteral("mode")).toInt(0), 2)));
        m_model->setTrigSource(qBound(0, trig.value(QStringLiteral("source")).toInt(0), m_model->numChannels() - 1));
        m_model->setTrigEdge(static_cast<TrigEdge>(qBound(0, trig.value(QStringLiteral("edge")).toInt(0), 1)));
        const double lvl = trig.value(QStringLiteral("level")).toDouble(0.0);
        m_model->setTrigLevel(lvl);
        m_plotArea->applyTriggerLevel(lvl);
        m_model->setPulseWidthRangeUs(trig.value(QStringLiteral("pulseMinUs")).toDouble(1.0),
                                      trig.value(QStringLiteral("pulseMaxUs")).toDouble(100.0));
        m_model->setTrigHoldoffMs(0.0);
        if (trig.contains(QStringLiteral("autoPolicy"))) {
            m_scopeAutoTrigger = trig.value(QStringLiteral("autoPolicy")).toBool(false);
            m_scopeTriggerPolicyChosen = true;
        }
    }

    m_model->setAcqProcessMode(static_cast<AcqProcessMode>(
        qBound(0, root.value(QStringLiteral("acqProcessMode")).toInt(0), 4)));
    m_model->setAverageCount(root.value(QStringLiteral("averageCount")).toInt(16));

    const QJsonObject mathObj = root.value(QStringLiteral("math")).toObject();
    if (!mathObj.isEmpty()) {
        const auto cfg = WorkspacePresetIo::mathConfigFromJson(mathObj, m_model->mathConfig());
        m_model->setMathConfig(cfg);
        m_mathDock->setVisible(cfg.enabled);
    }

    const QJsonObject fftObj = root.value(QStringLiteral("fft")).toObject();
    if (!fftObj.isEmpty()) {
        const FftConfig fc = WorkspacePresetIo::fftConfigFromJson(fftObj);
        m_model->setFftConfig(fc);
        m_fftPanel->setConfig(fc);
        m_fftDock->setVisible(fc.enabled);
    }
    const QJsonObject eyeObj = root.value(QStringLiteral("eyeDiagram")).toObject();
    if (!eyeObj.isEmpty() && m_eyePanel)
        m_eyePanel->setConfig(WorkspacePresetIo::eyeDiagramConfigFromJson(eyeObj));
    if (root.contains(QStringLiteral("cursorPanelVisible")))
        m_cursorDock->setVisible(root.value(QStringLiteral("cursorPanelVisible")).toBool());

    bool panelVisible = false;
    SerialDecoderConfig sc = WorkspacePresetIo::serialConfigFromJson(
        root.value(QStringLiteral("serialDecode")).toObject(), &panelVisible);
    SpiDecoderConfig spic = WorkspacePresetIo::spiConfigFromJson(
        root.value(QStringLiteral("spiDecode")).toObject());
    const bool restoreSpi = (root.value(QStringLiteral("activeDecodeBus")).toString() == QStringLiteral("spi"));
    m_protocolDock->setVisible(panelVisible);
    m_measureDock->setVisible(root.value(QStringLiteral("measureVisible")).toBool(true));
    const QJsonArray mArr = root.value(QStringLiteral("enabledMetrics")).toArray();
    if (!mArr.isEmpty()) {
        QList<MeasureMetric> metrics;
        for (const auto &v : mArr) {
            const int idx = v.toInt(-1);
            if (idx >= 0 && idx < int(MeasureMetric::Count))
                metrics.append(static_cast<MeasureMetric>(idx));
        }
        if (!metrics.isEmpty()) m_measurePanel->setEnabledMetrics(metrics);
    }
    m_measurePanel->setStatsEnabled(root.value(QStringLiteral("statsEnabled")).toBool(false));
    const int savedMeasureMode = qBound(0, root.value(QStringLiteral("measureMode")).toInt(int(MeasureTableMode::View)),
                                        int(MeasureTableMode::AllCursors));
    const bool followLast = root.value(QStringLiteral("measureFollowLastCursor")).toBool(true);
    const CursorRef singleRef{root.value(QStringLiteral("measureSingleCursorGroup")).toInt(0),
                              root.value(QStringLiteral("measureSingleCursorId")).toInt(0)};
    const CursorRef startRef{root.value(QStringLiteral("measurePairStartGroup")).toInt(0),
                             root.value(QStringLiteral("measurePairStartId")).toInt(0)};
    const CursorRef endRef{root.value(QStringLiteral("measurePairEndGroup")).toInt(0),
                           root.value(QStringLiteral("measurePairEndId")).toInt(0)};
    for (auto *mp : {m_measurePanel, m_replayMeasurePanel}) {
        if (!mp) continue;
        const QSignalBlocker b(mp);
        mp->setCursorBinding(singleRef, followLast, startRef, endRef);
        mp->setTableMode(static_cast<MeasureTableMode>(savedMeasureMode));
    }
    if (m_recordPanel) {
        m_recordPanel->setMeasurementRange(savedMeasureMode);
        m_recordPanel->setMeasurementCursors(startRef, endRef);
    }

    m_channelSidebar->syncFromModel();
    m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()), m_model->trigSource(),
                                static_cast<int>(m_model->trigEdge()), m_model->trigLevel());
    m_paramPanel->syncPulseRangeUi(m_model->pulseMinUs(), m_model->pulseMaxUs());
    m_paramPanel->syncMathUi(m_model->mathConfig());
    m_paramPanel->syncFftUi(m_model->fftConfig());
    m_reservedDecodeBus = restoreSpi ? DecodeBus::Spi : DecodeBus::Serial;
    m_protocolDockWidget->setReservedBus({});
    const bool protoVisible = !m_protocolDock->isHidden();
    sc.enabled = protoVisible && !restoreSpi;
    spic.enabled = protoVisible && restoreSpi;
    m_protocolController->setConfig(sc, true);
    m_protocolController->setSpiConfig(spic, true);
    m_protocolController->setActiveBus(restoreSpi ? ProtocolBusKind::Spi : ProtocolBusKind::Serial, true);
    syncAnalysisDocks();

    if (auto *w = m_plotArea->activeWidget()) {
        m_paramPanel->syncAcqDisplayUi(m_model->acqProcessMode(), m_model->averageCount(),
                                       w->traceRenderMode(), w->persistenceMs(),
                                       w->xyEnabled(), w->xyChannelX(), w->xyChannelY(),
                                       m_autoRollEnabled);
        m_paramPanel->refreshCursorSources();
        m_paramPanel->syncCursorUiFromWidget();
    }
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    refreshQuickBarTriggerUi();
    updateAcquisitionControls();
    updateMeasurements();
    if (m_storageController && m_storageController->lastStorageInfo().valid)
        updateStorageUi();
}

void MainWindow::saveStateToSettings() const
{
    if (m_hasBoardCaps) {
        const_cast<MainWindow *>(this)->cacheBoardLocalUiState(m_boardCaps.board_id);
    }
    WorkspacePresetIo::saveLayoutToSettings(exportStateToJson());
    QSettings settings;
    settings.setValue(QStringLiteral("window/v4Geometry"), saveGeometry());
    const QByteArray dockState = m_preZenDockState.isEmpty() ? saveState(kDockStateVersion) : m_preZenDockState;
    settings.setValue(QStringLiteral("window/v4DockState"), dockState);
    settings.setValue(QStringLiteral("window/v4DockStateVersion"), kDockStateVersion);
    settings.setValue(QStringLiteral("window/v4TopParamsCollapsed"), m_paramsCollapsed);
    settings.setValue(QStringLiteral("display/timeZone"), displayTimeZoneSettingId());
    settings.setValue(QStringLiteral("display/channelLabelMode"), static_cast<int>(m_channelLabelMode));
}

void MainWindow::syncReplayChannelAliasesFromActiveRecord()
{
    if (!m_replayModel || !m_recordPanel) return;
    const auto rec = m_recordPanel->activeReplayRecord();
    bool anyChanged = false;
    for (int ch = 0; ch < m_replayModel->numChannels(); ++ch) {
        QString alias;
        if (rec && ch < 32) {
            const QString raw = rec->info.channelNames[size_t(ch)].trimmed();
            const QString def = QStringLiteral("CH%1").arg(ch);
            if (!raw.isEmpty() && raw.compare(def, Qt::CaseInsensitive) != 0)
                alias = raw;
        }
        if (m_replayModel->channelInfo(ch).alias != alias) {
            m_replayModel->setChannelAlias(ch, alias);
            anyChanged = true;
        }
    }
    if (anyChanged && m_replayFftPanel && m_fftDock && !m_fftDock->isHidden()
        && currentModel() == m_replayModel && m_replayModel->fftConfig().enabled) {
        m_replayFftPanel->refreshSpectrum();
    }
}

void MainWindow::persistChannelNamesForSmbRecord(quint64 recordId, const QString &directory, bool retryInBackground)
{
    if (!m_model || recordId == 0) return;
    std::array<QString, 32> names{};
    bool hasAny = false;
    for (int ch = 0; ch < qMin(32, m_model->numChannels()); ++ch) {
        const QString alias = m_model->channelInfo(ch).alias.trimmed();
        const QString def = QStringLiteral("CH%1").arg(ch);
        if (!alias.isEmpty() && alias.compare(def, Qt::CaseInsensitive) != 0) {
            names[size_t(ch)] = alias;
            hasAny = true;
        }
    }
    if (!hasAny) return;

    // 后台写入记录目录 channel_names.json（同时本机 QSettings 兜底），不阻塞 UI 线程
    QtConcurrent::run(ScopeThreadPools::backgroundIoPool(),
                      [directory, recordId, names, retryInBackground]() {
        const int maxAttempts = retryInBackground ? 6 : 2;
        for (int attempt = 0; attempt < maxAttempts; ++attempt) {
            bool savedToDir = false;
            saveSmbRecordChannelNames(directory, recordId, names, nullptr, &savedToDir);
            if (savedToDir || attempt + 1 >= maxAttempts) break;
            QThread::msleep(300);
        }
    });
}

void MainWindow::applyChannelLabelMode(WaveformWidget::ChannelLabelMode mode, bool saveSettings)
{
    m_channelLabelMode = mode;
    if (m_plotArea) m_plotArea->applyChannelLabelMode(mode);
    if (m_replayPlotArea) m_replayPlotArea->applyChannelLabelMode(mode);
    if (saveSettings) {
        QSettings settings;
        settings.setValue(QStringLiteral("display/channelLabelMode"), static_cast<int>(mode));
    }
}

void MainWindow::loadStateFromSettings()
{
    QJsonObject obj;
    if (WorkspacePresetIo::loadLayoutFromSettings(obj)) {
        // 冷启动始终默认关闭波形余晖（0 ms），避免历史会话或旧版残留余晖跨重启延续
        obj.insert(QStringLiteral("persistenceMs"), 0);
        applyStateFromJson(obj);
    }

    const QSettings settings;
    const int savedChLabel = qBound(0, settings.value(QStringLiteral("display/channelLabelMode"), 0).toInt(), 2);
    applyChannelLabelMode(static_cast<WaveformWidget::ChannelLabelMode>(savedChLabel), false);
    const QString savedTz = settings.contains(QStringLiteral("display/timeZone"))
        ? settings.value(QStringLiteral("display/timeZone")).toString()
        : displayTimeZoneSettingId();
    applyDisplayTimeZone(savedTz, false, false);
    const int savedVer = settings.value(QStringLiteral("window/v4DockStateVersion"), 0).toInt();
    const QByteArray geom = settings.value(QStringLiteral("window/v4Geometry")).toByteArray();
    if (!geom.isEmpty()) restoreGeometry(geom);
    if (savedVer == kDockStateVersion) {
        const QByteArray dockState = settings.value(QStringLiteral("window/v4DockState")).toByteArray();
        if (!dockState.isEmpty()) restoreState(dockState, kDockStateVersion);
        setTopParamsCollapsed(settings.value(QStringLiteral("window/v4TopParamsCollapsed"), false).toBool());
    } else {
        applyWorkspacePreset(WorkspacePreset::DefaultScope);
    }
    syncTopConsoleGeometry();
    syncAnalysisDocks();
}

bool MainWindow::savePresetToFile(const QString &filePath, QString *errOut) const
{
    return WorkspacePresetIo::saveJsonToFile(filePath, exportStateToJson(), errOut);
}

bool MainWindow::loadPresetFromFile(const QString &filePath, QString *errOut)
{
    QJsonObject obj;
    if (!WorkspacePresetIo::loadJsonFromFile(filePath, obj, errOut))
        return false;
    applyStateFromJson(obj);
    if (canLiveReconfigure()) scheduleLiveReconfigure();
    return true;
}

void MainWindow::savePreset()
{
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("保存示波器配置预设"),
        QStringLiteral("scope_preset.json"), QStringLiteral("配置预设 (*.json)"));
    if (path.isEmpty()) return;
    QString err;
    if (!savePresetToFile(path, &err))
        QMessageBox::warning(this, QStringLiteral("保存预设失败"), err);
    else
        statusBar()->showMessage(QStringLiteral("已保存配置预设：%1").arg(path), 4000);
}

void MainWindow::loadPreset()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("载入示波器配置预设"),
        QString(), QStringLiteral("配置预设 (*.json);;历史预设兼容 (*.wdcfg);;所有文件 (*.*)"));
    if (path.isEmpty()) return;
    QString err;
    if (!loadPresetFromFile(path, &err))
        QMessageBox::warning(this, QStringLiteral("载入预设失败"), err);
    else
        statusBar()->showMessage(QStringLiteral("已载入配置预设：%1").arg(path), 4000);
}

void MainWindow::resetToDefaultConfig()
{
    if (m_running) {
        statusBar()->showMessage(QStringLiteral("请先停止采集再恢复默认设置"), 3000);
        return;
    }
    WorkspacePresetIo::clearSavedLayout();
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        auto &cd = m_model->channelWritable(ch);
        cd.enabled = (ch == 0);
        cd.visible = (ch == 0);
        cd.alias.clear();
        cd.color = m_model->defaultColor(ch);
        cd.configuredRangeV = 5.0;
        cd.coupling = CouplingMode::DC;
        cd.imp50Ohm = false;
        cd.probe = 1.0;
        cd.unit = QStringLiteral("V");
        cd.inverted = false;
        cd.bwLimitHz = 0;
        cd.displayVoltPerDiv = 1.0;
        cd.displayOffsetV = 0.0;
    }
    m_sampleRateCombo->setCurrentIndex(0);
    if (m_memDepthCombo) {
        const QSignalBlocker blockMem(m_memDepthCombo);
        m_memDepthCombo->setCurrentIndex(0);
    }
    if (m_trigPosCombo) {
        const QSignalBlocker blockPos(m_trigPosCombo);
        m_trigPosCombo->setCurrentIndex(1);
    }
    m_plotArea->setMode(PlotArea::Single);
    syncTriggerReferenceToPlots(false);
    if (auto *w = m_plotArea->activeWidget()) {
        w->setChannelMask(0x1u);
        w->setFocusChannel(0);
        w->setPerChannelVertical(true);
        w->setTraceRenderMode(TraceRenderMode::Linear);
        w->setPersistenceMs(0);
        w->setXyMode(false, 0, 1);
        w->setZoomEnabled(false);
        w->setTimeScaleMs(0.05);
        w->resetHorizontalPositionToReference();
        w->setCursorState(CursorWorkspaceState::makeDefault());
    }
    m_autoRollEnabled = false;
    applyDisplayTimeZone(QStringLiteral("LOCAL"), true, false);
    m_model->setTrigMode(TrigMode::Software);
    m_model->setTrigSource(0);
    m_model->setTrigEdge(TrigEdge::Rising);
    m_model->setTrigLevel(0.0);
    m_model->setPulseWidthRangeUs(1.0, 100.0);
    m_model->setTrigHoldoffMs(0.0);
    m_model->setAcqProcessMode(AcqProcessMode::Sample);
    m_model->setAverageCount(16);
    m_model->setMathConfig(MathConfig{});
    FftConfig fc;
    m_model->setFftConfig(fc);
    m_fftPanel->setConfig(fc);
    m_model->clearRefWaveform(0);
    m_model->clearRefWaveform(1);
    m_measurePanel->setEnabledMetrics({MeasureMetric::Min, MeasureMetric::Max, MeasureMetric::Mean,
                                       MeasureMetric::Vpp, MeasureMetric::Freq, MeasureMetric::Rms});
    m_measurePanel->setStatsEnabled(false);
    for (auto *mp : {m_measurePanel, m_replayMeasurePanel}) {
        if (!mp) continue;
        const QSignalBlocker b(mp);
        mp->setCursorBinding({}, true, {}, {});
        mp->setTableMode(MeasureTableMode::Recent);
    }
    if (m_recordPanel) {
        m_recordPanel->setMeasurementRange(0);
        m_recordPanel->setMeasurementCursors({}, {});
    }
    m_channelSidebar->setSelectedChannel(0);
    m_channelSidebar->syncFromModel();
    m_paramPanel->syncTriggerUi(0, 0, 0, 0.0);
    m_paramPanel->syncPulseRangeUi(1.0, 100.0);
    m_paramPanel->syncMathUi(MathConfig{});
    m_paramPanel->syncFftUi(fc);

    m_reservedDecodeBus = DecodeBus::Serial;
    m_protocolDockWidget->setReservedBus({});
    if (m_protocolController) {
        m_protocolController->setConfig(SerialDecoderConfig{}, true);
        m_protocolController->setSpiConfig(SpiDecoderConfig{}, true);
        m_protocolController->setActiveBus(ProtocolBusKind::Serial, true);
    }

    m_paramPanel->syncAcqDisplayUi(AcqProcessMode::Sample, 16, TraceRenderMode::Linear, 0, false, 0, 1, false);
    syncRefButtonsUi();
    if (m_paramPanel) {
        m_paramPanel->refreshCursorSources();
        m_paramPanel->syncCursorUiFromWidget();
    }
    resetDockLayout();
    refreshFocusVerticalUi();
    refreshQuickBarHorizontalUi();
    refreshQuickBarTriggerUi();
    updateAcquisitionControls();
    updateMeasurements();
    if (m_storageController && m_storageController->lastStorageInfo().valid)
        updateStorageUi();
    statusBar()->showMessage(QStringLiteral("已恢复默认设置"), 3000);
}

DockTitleBar *MainWindow::dockTitleBar(QDockWidget *dock) const
{
    if (!dock) return nullptr;
    if (dock == m_generalDock) return m_generalDockTitle;
    if (dock == m_channelsDock) return m_channelsDockTitle;
    if (dock == m_measureDock) return m_measureDockTitle;
    if (dock == m_acqDispDock) return m_acqDispDockTitle;
    if (dock == m_mathDock) return m_mathDockTitle;
    if (dock == m_eyeDock) return m_eyeDockTitle;
    if (dock == m_fftDock) return m_fftDockTitle;
    if (dock == m_cursorDock) return m_cursorDockTitle;
    if (dock == m_protocolDock) return m_protocolDockTitle;
    return nullptr;
}

void MainWindow::arrangeWorkspaceDocks()
{
    const QList<QDockWidget *> docks = {m_generalDock, m_channelsDock, m_measureDock,
        m_acqDispDock, m_mathDock, m_fftDock, m_eyeDock, m_cursorDock, m_protocolDock};
    for (QDockWidget *dock : docks) {
        dock->hide();
        if (dock->isFloating()) dock->setFloating(false);
        removeDockWidget(dock);
    }
    addDockWidget(Qt::TopDockWidgetArea, m_generalDock);
    addDockWidget(Qt::LeftDockWidgetArea, m_channelsDock);
    addDockWidget(Qt::RightDockWidgetArea, m_acqDispDock);
    addDockWidget(Qt::RightDockWidgetArea, m_mathDock);
    addDockWidget(Qt::RightDockWidgetArea, m_cursorDock);
    addDockWidget(Qt::BottomDockWidgetArea, m_measureDock);
    addDockWidget(Qt::BottomDockWidgetArea, m_fftDock);
    addDockWidget(Qt::BottomDockWidgetArea, m_eyeDock);
    addDockWidget(Qt::BottomDockWidgetArea, m_protocolDock);
}

void MainWindow::applyWorkspacePreset(WorkspacePreset preset)
{
    if (preset == WorkspacePreset::ZenFullPlot) {
        m_preZenDockState = saveState(kDockStateVersion);
        for (QDockWidget *dock : {m_generalDock, m_channelsDock, m_measureDock, m_acqDispDock,
                                  m_mathDock, m_fftDock, m_eyeDock, m_cursorDock, m_protocolDock})
            dock->hide();
        syncTopConsoleCornerUi();
        syncAnalysisDocks();
        return;
    }

    m_preZenDockState.clear();
    if (m_powerQualityAct && preset != WorkspacePreset::SpectrumPower)
        m_powerQualityAct->setChecked(false);
    arrangeWorkspaceDocks();
    m_generalDock->show();
    m_channelsDock->show();
    setTopParamsCollapsed(false);
    syncTopConsoleGeometry();

    switch (preset) {
    case WorkspacePreset::DefaultScope:
        m_measureDock->show();
        resizeDocks({m_channelsDock}, {316}, Qt::Horizontal);
        resizeDocks({m_measureDock}, {168}, Qt::Vertical);
        statusBar()->showMessage(QStringLiteral("已切换至「默认示波布局」"), 2500);
        break;

    case WorkspacePreset::SpectrumPower:
        m_fftDock->show();
        m_mathDock->show();
        if (m_powerQualityAct) m_powerQualityAct->setChecked(true);
        resizeDocks({m_channelsDock, m_mathDock}, {308, 300}, Qt::Horizontal);
        resizeDocks({m_fftDock}, {296}, Qt::Vertical);
        statusBar()->showMessage(QStringLiteral("已切换至「频谱与电源分析」布局"), 2500);
        break;

    case WorkspacePreset::ProtocolDebug: {
        auto toKind = [](DecodeBus b) -> ProtocolBusKind {
            switch (b) {
            case DecodeBus::Spi:      return ProtocolBusKind::Spi;
            case DecodeBus::I2c:      return ProtocolBusKind::I2c;
            case DecodeBus::Can:      return ProtocolBusKind::Can;
            case DecodeBus::Arinc429: return ProtocolBusKind::Arinc429;
            case DecodeBus::Mil1553:  return ProtocolBusKind::Mil1553;
            case DecodeBus::Serial:
            default:                  return ProtocolBusKind::Serial;
            }
        };
        m_protocolDockWidget->setReservedBus(QString());
        if (m_protocolController)
            m_protocolController->setActiveBus(toKind(m_reservedDecodeBus), true);
        m_protocolDock->show();
        resizeDocks({m_channelsDock}, {308}, Qt::Horizontal);
        resizeDocks({m_protocolDock}, {250}, Qt::Vertical);
        statusBar()->showMessage(QStringLiteral("已切换至「协议解码调试」布局"), 2500);
        break;
    }

    case WorkspacePreset::PrecisionMeasure:
        m_cursorDock->show();
        m_measureDock->show();
        resizeDocks({m_channelsDock, m_cursorDock}, {308, 300}, Qt::Horizontal);
        resizeDocks({m_measureDock}, {200}, Qt::Vertical);
        statusBar()->showMessage(QStringLiteral("已切换至「多通道精测与光标」布局"), 2500);
        break;

    case WorkspacePreset::TriggerCapture:
        m_acqDispDock->show();
        m_measureDock->show();
        resizeDocks({m_channelsDock, m_acqDispDock}, {308, 308}, Qt::Horizontal);
        resizeDocks({m_measureDock}, {168}, Qt::Vertical);
        statusBar()->showMessage(QStringLiteral("已切换至「高级触发与采集」布局"), 2500);
        break;

    case WorkspacePreset::FullAnalysis:
        tabifyDockWidget(m_acqDispDock, m_mathDock);
        tabifyDockWidget(m_mathDock, m_cursorDock);
        tabifyDockWidget(m_measureDock, m_fftDock);
        tabifyDockWidget(m_fftDock, m_eyeDock);
        tabifyDockWidget(m_eyeDock, m_protocolDock);
        for (QDockWidget *dock : {m_acqDispDock, m_mathDock, m_cursorDock,
                                  m_measureDock, m_fftDock, m_eyeDock, m_protocolDock})
            dock->show();
        m_acqDispDock->raise();
        m_measureDock->raise();
        resizeDocks({m_channelsDock, m_acqDispDock}, {308, 308}, Qt::Horizontal);
        resizeDocks({m_measureDock}, {230}, Qt::Vertical);
        statusBar()->showMessage(QStringLiteral("已切换至「全景分析工作台」布局"), 2500);
        break;

    case WorkspacePreset::DualScreenFloat: {
        setTopParamsCollapsed(true);
        syncTopConsoleGeometry();
        resizeDocks({m_channelsDock}, {280}, Qt::Horizontal);

        auto toKind = [](DecodeBus b) -> ProtocolBusKind {
            switch (b) {
            case DecodeBus::Spi:      return ProtocolBusKind::Spi;
            case DecodeBus::I2c:      return ProtocolBusKind::I2c;
            case DecodeBus::Can:      return ProtocolBusKind::Can;
            case DecodeBus::Arinc429: return ProtocolBusKind::Arinc429;
            case DecodeBus::Mil1553:  return ProtocolBusKind::Mil1553;
            case DecodeBus::Serial:
            default:                  return ProtocolBusKind::Serial;
            }
        };
        if (m_protocolDockWidget)
            m_protocolDockWidget->setReservedBus(QString());
        if (m_protocolController)
            m_protocolController->setActiveBus(toKind(m_reservedDecodeBus), true);

        const QList<QDockWidget *> floatDocks = {m_protocolDock, m_fftDock, m_eyeDock, m_measureDock};
        for (QDockWidget *dock : floatDocks) {
            if (!dock) continue;
            if (DockTitleBar *tb = dockTitleBar(dock))
                tb->setPinned(false);
            dock->setFloating(true);
            dock->show();
            dock->raise();
        }
        if (m_fftDock && m_eyeDock) {
            tabifyDockWidget(m_fftDock, m_eyeDock);
            m_fftDock->raise();
        }

        QScreen *primaryScr = (windowHandle() && windowHandle()->screen())
                                  ? windowHandle()->screen()
                                  : QGuiApplication::primaryScreen();
        QScreen *secondaryScr = nullptr;
        for (QScreen *s : QGuiApplication::screens()) {
            if (s && s != primaryScr) {
                secondaryScr = s;
                break;
            }
        }

        auto placeFloating = [](QDockWidget *dock, const QRect &target, const QRect &avail) {
            if (!dock) return;
            const int fTop = qMax(0, dock->geometry().top() - dock->frameGeometry().top());
            const int fBottom = qMax(0, dock->frameGeometry().bottom() - dock->geometry().bottom());
            const int fLeft = qMax(0, dock->geometry().left() - dock->frameGeometry().left());
            const int fRight = qMax(0, dock->frameGeometry().right() - dock->geometry().right());
            const int safeTop = fTop > 0 ? fTop : 0;
            const int safeLeft = fLeft > 0 ? fLeft : 0;
            const int safeRight = fRight > 0 ? fRight : 0;
            const int safeBottom = fBottom > 0 ? fBottom : 0;

            const int w = qBound(200, target.width() - safeLeft - safeRight, qMax(200, avail.width() - safeLeft - safeRight));
            const int h = qBound(140, target.height() - safeTop - safeBottom, qMax(140, avail.height() - safeTop - safeBottom));
            const int minX = avail.left() + safeLeft;
            const int maxX = qMax(minX, avail.right() + 1 - safeRight - w);
            const int minY = avail.top() + safeTop;
            const int maxY = qMax(minY, avail.bottom() + 1 - safeBottom - h);
            const int x = qBound(minX, target.left() + safeLeft, maxX);
            const int y = qBound(minY, target.top() + safeTop, maxY);
            dock->setGeometry(x, y, w, h);
        };

        if (secondaryScr) {
            const QRect avail = secondaryScr->availableGeometry();
            const int leftW = qRound(avail.width() * 0.52);
            const int rightW = avail.width() - leftW;
            const int topH = qRound(avail.height() * 0.54);
            const int botH = avail.height() - topH;

            placeFloating(m_protocolDock, QRect(avail.left(), avail.top(), leftW, avail.height()), avail);
            placeFloating(m_fftDock,      QRect(avail.left() + leftW, avail.top(), rightW, topH), avail);
            placeFloating(m_eyeDock,      QRect(avail.left() + leftW, avail.top(), rightW, topH), avail);
            placeFloating(m_measureDock,  QRect(avail.left() + leftW, avail.top() + topH, rightW, botH), avail);
            if (m_fftDock) m_fftDock->raise();

            const QString msg = QStringLiteral("已切换至「双屏独立悬浮布局」：协议 / FFT·眼图 / 测量已平铺至副屏");
            ScopeToast::showToast(this, msg, ScopeToast::Level::Success, 3000);
            statusBar()->showMessage(msg, 3500);
        } else {
            const QRect avail = primaryScr ? primaryScr->availableGeometry() : QRect(0, 0, 1280, 720);
            const int protoW = qMin(760, qMax(360, avail.width() - 60));
            const int protoH = qMin(440, qMax(240, avail.height() - 100));
            const int fftW   = qMin(640, qMax(320, avail.width() - 100));
            const int fftH   = qMin(320, qMax(200, avail.height() - 120));
            const int measW  = qMin(640, qMax(320, avail.width() - 140));
            const int measH  = qMin(240, qMax(160, avail.height() - 140));

            const int baseX = avail.left() + 40;
            const int baseY = avail.top() + 56;
            placeFloating(m_protocolDock, QRect(baseX, baseY, protoW, protoH), avail);
            placeFloating(m_fftDock,      QRect(baseX + 48, baseY + 42, fftW, fftH), avail);
            placeFloating(m_eyeDock,      QRect(baseX + 48, baseY + 42, fftW, fftH), avail);
            placeFloating(m_measureDock,  QRect(baseX + 96, baseY + 84, measW, measH), avail);
            if (m_fftDock) m_fftDock->raise();

            const QString msg = QStringLiteral("已切换至「双屏独立悬浮布局」（单屏模式：已安全级联悬浮摆放）");
            ScopeToast::showToast(this, msg, ScopeToast::Level::Info, 3000);
            statusBar()->showMessage(msg, 3500);
        }
        break;
    }

    case WorkspacePreset::ZenFullPlot:
        break;
    }

    syncAnalysisDocks();
}

void MainWindow::syncQuickCursorMode()
{
    const auto *plot = activePlot();
    m_quickBar->syncCursorMode(!m_cursorDock->isHidden() && plot
                              ? plot->cursorMode() : WaveformWidget::CursorOff);
}

void MainWindow::syncAnalysisDocks()
{
    if (!m_eyeDock->isHidden()) m_eyePanel->requestRefresh();
    // isHidden tracks explicitly closed docks, including when switching tabs.
    const bool mathOn = !m_mathDock->isHidden();
    for (PlotArea *area : {m_plotArea, m_replayPlotArea}) {
        auto *model = area == m_plotArea ? m_model : m_replayModel;
        auto math = model->mathConfig();
        if (math.enabled != mathOn) {
            math.enabled = mathOn;
            model->setMathConfig(math);
        }
        if (!mathOn) {
            for (auto *plot : area->widgets()) {
                if (plot->focusChannel() == WaveformModel::kMathChannelIndex) {
                    const auto channels = displayedChannelsForPlot(model, plot);
                    plot->setFocusChannel(channels.isEmpty() ? 0 : channels.first());
                }
            }
        }
    }

    const bool fftOn = !m_fftDock->isHidden();
    for (auto *model : {m_model, m_replayModel}) {
        auto fft = model->fftConfig();
        if (fft.enabled == fftOn) continue;
        fft.enabled = fftOn;
        model->setFftConfig(fft);
        (model == m_model ? m_fftPanel : m_replayFftPanel)->setConfig(fft);
    }
    m_recordPanel->setFftSamplePoints(fftOn ? m_replayModel->fftConfig().samplePoints : 0);

    const bool cursorOn = !m_cursorDock->isHidden();
    const bool cursorWasOn = activePlot() && activePlot()->cursorOverlayEnabled();
    for (auto *area : {m_plotArea, m_replayPlotArea})
        for (auto *plot : area->widgets())
            plot->setCursorOverlayEnabled(cursorOn);
    if (cursorOn && !cursorWasOn && activePlot() && activePlot()->cursorMode() == WaveformWidget::CursorOff) {
        const auto state = activePlot()->cursorState();
        const bool hasActiveGroup = std::any_of(state.groups.cbegin(), state.groups.cend(), [](const CursorGroup &group) {
            return group.enabled && group.mode != WaveformWidget::CursorOff;
        });
        if (!hasActiveGroup) setCursorMode(WaveformWidget::CursorX);
    }
    syncQuickCursorMode();

    m_protocolVisible = !m_protocolDock->isHidden();
    auto decodeBusToKind = [](DecodeBus b) -> ProtocolBusKind {
        switch (b) {
        case DecodeBus::Spi:      return ProtocolBusKind::Spi;
        case DecodeBus::I2c:      return ProtocolBusKind::I2c;
        case DecodeBus::Can:      return ProtocolBusKind::Can;
        case DecodeBus::Arinc429: return ProtocolBusKind::Arinc429;
        case DecodeBus::Mil1553:  return ProtocolBusKind::Mil1553;
        case DecodeBus::Serial:
        default:                  return ProtocolBusKind::Serial;
        }
    };
    const ProtocolBusKind targetKind = decodeBusToKind(m_reservedDecodeBus);
    if (m_protocolController->activeBus() != targetKind)
        m_protocolController->setActiveBus(targetKind, true);
    if (m_protocolController->isActiveBusEnabled() != m_protocolVisible) {
        if (!m_protocolVisible) m_protocolController->cancelFullRecordDecode();
        m_protocolController->setActiveBusEnabled(m_protocolVisible, true);
    }

    const bool measureOn = !m_measureDock->isHidden();
    if (m_measureVisible != measureOn) {
        m_measureVisible = measureOn;
        if (measureOn) {
            updateMeasurements();
        } else {
            ++m_measurementRevision;
            m_measurementPending = false;
        }
    } else if (cursorOn != cursorWasOn && isCursorDrivenMeasureMode()) {
        updateMeasurements();
    }
}

void MainWindow::selectDecodeBus(DecodeBus bus, const QString &label)
{
    Q_UNUSED(label);
    m_reservedDecodeBus = bus;
    m_protocolDockWidget->setReservedBus(QString());
    if (m_protocolController) {
        ProtocolBusKind kind = ProtocolBusKind::Serial;
        switch (bus) {
        case DecodeBus::Spi:      kind = ProtocolBusKind::Spi; break;
        case DecodeBus::I2c:      kind = ProtocolBusKind::I2c; break;
        case DecodeBus::Can:      kind = ProtocolBusKind::Can; break;
        case DecodeBus::Arinc429: kind = ProtocolBusKind::Arinc429; break;
        case DecodeBus::Mil1553:  kind = ProtocolBusKind::Mil1553; break;
        case DecodeBus::Serial:
        default:                  kind = ProtocolBusKind::Serial; break;
        }
        m_protocolController->setActiveBus(kind, true);
        if (m_protocolDockWidget && (!m_stack || m_stack->currentWidget() == m_livePage)) {
            const double sr = selectedSampleRateHz();
            if (sr > 0.0) {
                if (kind == ProtocolBusKind::Serial)
                    m_protocolDockWidget->setSerialOversampleInfo(sr, m_protocolController->config().baudRate);
                else if (isGenericBusKind(kind))
                    m_protocolDockWidget->setBusOversampleInfo(kind, sr);
            }
        }
        if (m_errorMonitor && m_errorMonitor->isRunning()) {
            m_errorMonitor->updateProtocolConfig(
                kind,
                m_protocolController->config(),
                m_protocolController->spiConfig(),
                m_protocolController->currentGenericBusFullConfig());
        }
    }
    m_protocolDock->show();
    m_protocolDock->raise();
    syncAnalysisDocks();
}

void MainWindow::toggleZenMode()
{
    if (m_preZenDockState.isEmpty()) {
        applyWorkspacePreset(WorkspacePreset::ZenFullPlot);
        statusBar()->showMessage(QStringLiteral("已进入专注全屏波形模式（按 F11 恢复）"), 3500);
    } else {
        const QByteArray previous = m_preZenDockState;
        m_preZenDockState.clear();
        if (!restoreState(previous, kDockStateVersion))
            applyWorkspacePreset(WorkspacePreset::DefaultScope);
        syncTopConsoleGeometry();
        syncAnalysisDocks();
        statusBar()->showMessage(QStringLiteral("已退出专注全屏模式"), 2500);
    }
}

void MainWindow::setTopParamsCollapsed(bool collapsed)
{
    m_paramsCollapsed = collapsed;
    if (m_paramsCollapseBox)
        m_paramsCollapseBox->setVisible(!collapsed);
    syncTopConsoleGeometry();
}

void MainWindow::toggleTopConsoleFloating()
{
    if (!m_generalDock) return;
    const bool wasHidden = m_generalDock->isHidden();
    if (wasHidden)
        m_generalDock->show();

    if (!m_generalDock->isFloating()) {
        if (m_generalDockTitle && m_generalDockTitle->isPinned())
            m_generalDockTitle->setPinned(false);
        m_generalDock->setFloating(true);
        syncTopConsoleGeometry();
        const int minW = m_modeHeader ? (m_modeHeader->minimumSizeHint().width() + 10) : 1080;
        const int targetW = qMax(minW, qMin(width() - 24, 1340));
        const int titleH = m_generalDockTitle ? m_generalDockTitle->height() : 24;
        const int bodyH = m_topConsoleBox ? m_topConsoleBox->minimumHeight() : 115;
        const int targetH = bodyH + titleH + 2;
        const int localX = qMax(12, (width() - targetW) / 2);
        const int localY = (menuBar() ? menuBar()->height() : 26) + 10;
        m_generalDock->setGeometry(QRect(mapToGlobal(QPoint(localX, localY)), QSize(targetW, targetH)));
        m_generalDock->raise();
        m_generalDock->activateWindow();
    } else {
        m_generalDock->setFloating(false);
        const Qt::DockWidgetArea area = dockWidgetArea(m_generalDock);
        if (area != Qt::TopDockWidgetArea && area != Qt::BottomDockWidgetArea)
            addDockWidget(Qt::TopDockWidgetArea, m_generalDock);
        m_generalDock->show();
        syncTopConsoleGeometry();
    }
    syncTopConsoleCornerUi();
}

void MainWindow::syncTopConsoleGeometry()
{
    if (!m_generalDock || !m_topConsoleBox) return;
    const bool floating = m_generalDock->isFloating();
    const Qt::DockWidgetArea area = dockWidgetArea(m_generalDock);
    const bool horizRibbon = !floating &&
        (area == Qt::TopDockWidgetArea || area == Qt::BottomDockWidgetArea || area == Qt::NoDockWidgetArea);

    if (m_generalDockTitle) {
        QDockWidget::DockWidgetFeatures feats = m_generalDock->features();
        if (horizRibbon) feats |= QDockWidget::DockWidgetVerticalTitleBar;
        else feats &= ~QDockWidget::DockWidgetVerticalTitleBar;
        m_generalDock->setFeatures(feats);
        m_generalDockTitle->setVerticalRibbonMode(horizRibbon);
    }

    const int row1H = m_modeHeader ? qMax(44, m_modeHeader->minimumHeight()) : 0;
    const int row2H = (!m_paramsCollapsed && m_sessionStrip) ? qMax(36, m_sessionStrip->minimumHeight()) : 0;
    const int totalH = qMax(row1H, row1H + row2H);

    m_topConsoleBox->setMinimumHeight(totalH);
    m_topConsoleBox->setMaximumHeight(totalH);
    if (m_paramsCollapseBox && m_paramsCollapseBox->layout())
        m_paramsCollapseBox->layout()->activate();
    if (m_topConsoleBox->layout())
        m_topConsoleBox->layout()->activate();
    m_topConsoleBox->updateGeometry();

    if (horizRibbon) {
        if (!m_generalDock->isHidden())
            resizeDocks({m_generalDock}, {totalH}, Qt::Vertical);
    } else if (floating && m_generalDock->isVisible()) {
        if (m_generalDock->layout())
            m_generalDock->layout()->activate();
        const int titleH = m_generalDockTitle ? m_generalDockTitle->height() : 24;
        const int wantH = totalH + titleH + 2;
        const int minW = m_modeHeader ? (m_modeHeader->minimumSizeHint().width() + 10) : 1080;
        const int wantW = qMax(m_generalDock->width(), minW);
        if (m_generalDock->height() != wantH || m_generalDock->width() < wantW)
            m_generalDock->resize(wantW, wantH);
    }
    syncTopConsoleCornerUi();
}

void MainWindow::syncTopConsoleCornerUi()
{
    if (!m_generalDock) return;
    if (m_paramsCollapseBtn) {
        m_paramsCollapseBtn->setIcon(ScopeIcons::glyph(
            m_paramsCollapsed ? ScopeIcons::Glyph::ChevronDown : ScopeIcons::Glyph::ChevronUp,
            m_paramsCollapsed ? QColor(0x38, 0xBD, 0xF8) : QColor(0x9B, 0xB2, 0xC8), 13));
        m_paramsCollapseBtn->setToolTip(m_paramsCollapsed ? QStringLiteral("展开参数条") : QStringLiteral("收起参数条"));
    }
}

void MainWindow::dockAllFloatingWindows()
{
    const struct {
        QDockWidget *dock;
        Qt::DockWidgetArea defaultArea;
    } entries[] = {
        {m_generalDock,  Qt::TopDockWidgetArea},
        {m_channelsDock, Qt::LeftDockWidgetArea},
        {m_acqDispDock,  Qt::RightDockWidgetArea},
        {m_mathDock,     Qt::RightDockWidgetArea},
        {m_cursorDock,   Qt::RightDockWidgetArea},
        {m_measureDock,  Qt::BottomDockWidgetArea},
        {m_fftDock,      Qt::BottomDockWidgetArea},
        {m_eyeDock,      Qt::BottomDockWidgetArea},
        {m_protocolDock, Qt::BottomDockWidgetArea},
    };
    int dockedCount = 0;
    for (const auto &entry : entries) {
        if (!entry.dock || !entry.dock->isFloating()) continue;
        if (DockTitleBar *tb = dockTitleBar(entry.dock))
            tb->setPinned(false);
        const bool wasHidden = entry.dock->isHidden();
        entry.dock->setFloating(false);
        const Qt::DockWidgetArea area = dockWidgetArea(entry.dock);
        if (area == Qt::NoDockWidgetArea ||
            (entry.dock == m_generalDock && area != Qt::TopDockWidgetArea && area != Qt::BottomDockWidgetArea)) {
            addDockWidget(entry.defaultArea, entry.dock);
        }
        if (!wasHidden) entry.dock->show();
        ++dockedCount;
    }
    syncTopConsoleGeometry();
    syncAnalysisDocks();
    const QString msg = dockedCount > 0
        ? QStringLiteral("已将 %1 个悬浮窗体全部停靠回主窗").arg(dockedCount)
        : QStringLiteral("当前无独立悬浮窗体");
    ScopeToast::showToast(this, msg, ScopeToast::Level::Info, 2400);
    statusBar()->showMessage(msg, 2800);
}

void MainWindow::resetDockLayout()
{
    WorkspacePresetIo::clearSavedLayout();
    for (QDockWidget *dock : {m_generalDock, m_channelsDock, m_measureDock, m_acqDispDock,
                              m_mathDock, m_fftDock, m_eyeDock, m_cursorDock, m_protocolDock})
        dockTitleBar(dock)->setPinned(false);

    applyWorkspacePreset(WorkspacePreset::DefaultScope);
    statusBar()->showMessage(QStringLiteral("已恢复默认工作台布局"), 3000);
}

void MainWindow::scheduleSerialDecode()
{
    if (m_protocolController)
        m_protocolController->scheduleDecode();
}

void MainWindow::onUploadArrived(uint32_t chMask, uint64_t firstPoint, uint64_t totalPoints, uint16_t pointCount)
{
    if (!m_finiteAcquisition) m_latestStreamPoint = qMax(m_latestStreamPoint, firstPoint + pointCount);
    if (!m_receiveRateTimer.isValid()) m_receiveRateTimer.start();
    const qint64 elapsed = m_receiveRateTimer.elapsed();
    const quint64 pkts = m_comm ? m_comm->totalPackets() : 0;

    if (elapsed >= 500) {
        double pps = double(pkts - m_lastReceivePackets) * 1000.0 / elapsed;
        int chCount = 0;
        for (int i = 0; i < 32; ++i) if (chMask & (1u << i)) ++chCount;
        const bool warningActive = m_statusWarningTimer.isValid() && m_statusWarningTimer.elapsed() < m_statusWarningHoldMs;
        if (m_finiteAcquisition) {
            if (!warningActive && firstPoint + pointCount < totalPoints && totalPoints >= 65536) {
                statusBar()->showMessage(QStringLiteral("定长接收：%1 通道，进度 %2 / %3 点/通道，缺 %4 帧")
                    .arg(chCount).arg(firstPoint + pointCount).arg(totalPoints).arg(m_comm->lostPackets()), 1500);
            }
        } else if (!warningActive) {
            statusBar()->showMessage(QStringLiteral("接收中：%1 通道  %2 包/秒  丢 %3 包  累计 %4 点")
                .arg(chCount).arg(pps, 0, 'f', 0)
                .arg(m_comm ? m_comm->lostPackets() : 0).arg(totalPoints), 1500);
        }
        m_receiveRateTimer.restart();
        m_lastReceivePackets = pkts;
    }
}

void MainWindow::onAcquisitionFinished(bool finite, bool complete, const QString &message)
{
    if (m_acqController->takePulseFilterRejected()) {
        if (m_repeatCapture && m_comm->isConnected() && !m_stopping) {
            m_repeatTimer.start(5);
            return;
        }
        if (!m_repeatCapture && m_comm->isConnected() && !m_stopping) {
            m_model->rearmTrigger();
            restartFiniteWithCurrentConfig(false);
            return;
        }
    }

    if (finite) {
        const bool firstPlace = complete && !m_captureViewportPlaced;
        if (firstPlace) m_captureViewportPlaced = true;
        for (WaveformWidget *plot : m_plotArea->widgets()) {
            if (!plot) continue;
            if (firstPlace && m_sessionRecordingMode) {
                if (!plot->isUserDragging()) plot->showCaptureStart();
            } else {
                plot->syncViewportToCapture();
            }
        }
    }
    const bool forceNext = m_acqController->takeForceAfterFinish();
    if (forceNext && m_comm->isConnected()) {
        if (m_recordingMode) m_paramPanel->setRecordingStatus(message);
        m_model->rearmTrigger();
        restartFiniteWithCurrentConfig(true);
    } else if (finite && complete && m_repeatCapture && m_comm->isConnected()) {
        ++m_repeatRoundCount;
        m_pendingStatsSample = true;
        const quint8 ev = m_acqController->lastCompletedTriggerEvent();
        const QString trigText = ev ? triggerEventText(ev) : QStringLiteral("已触发");
        markTriggerActive(trigText);
        if (m_autoSetProbeActive) {
            m_repeatTimer.start(120);
            QTimer::singleShot(0, this, &MainWindow::completeAutoSetProbe);
        } else {
            const int repeatDelay = qMax(kRepeatIntervalMs, qRound(m_model->trigHoldoffMs()));
            m_repeatTimer.start(repeatDelay);
        }
        updateTriggerControls();
        refreshScopeSummary();
        if (!m_fftDock->isHidden() && currentModel() == m_model && m_model->fftConfig().enabled)
            m_fftPanel->refreshSpectrum();
        if (m_repeatRoundCount == 1) appendLog(message);
        if (!m_statusWarningTimer.isValid() || m_statusWarningTimer.elapsed() >= m_statusWarningHoldMs) {
            if (!m_repeatStatusTimer.isValid() || m_repeatStatusTimer.elapsed() >= 500 ||
                message != m_lastRepeatStatusMessage) {
                m_repeatStatusTimer.start();
                m_lastRepeatStatusMessage = message;
                if (m_recordingMode) m_paramPanel->setRecordingStatus(message);
                if (statusBar()->currentMessage() != message)
                    statusBar()->showMessage(message, 0);
            }
        }
        return;
    } else {
        m_trigWaitHoldoffTimer.stop();
        m_reconfigureTimer.stop();
        const bool finishProbe = finite && complete && m_autoSetProbeActive;
        if (!finishProbe) cancelAutoSetProbe();
        m_stopping = false;
        m_repeatCapture = false;
        m_repeatHasTriggered = false;
        m_showingTriggerWait = true;
        m_displayedRepeatTrigState.clear();
        m_lastRepeatStatusMessage.clear();
        m_repeatStatusTimer.invalidate();
        if (m_activeSmbRecordId > 0 && !m_activeSmbRecordDir.isEmpty()) {
            persistChannelNamesForSmbRecord(m_activeSmbRecordId, m_activeSmbRecordDir, false);
            m_activeSmbRecordId = 0;
            m_activeSmbRecordDir.clear();
        }
        m_running = false;
        m_model->setRunning(false);
        if (m_storageController) m_storageController->setPollingActive(false);
        if (m_sessionArchive) refreshDeviceStorageInfo(false);
        const bool hadOverflow = m_sessionArchive && m_lastRecOverflowCount > 0;
        const QString finalMsg = hadOverflow
            ? QStringLiteral("⚠ 录盘 #%1 已结束，期间硬件缓存溢出 %2 次（可能存在丢点）")
                  .arg(m_lastRecStatsId).arg(m_lastRecOverflowCount)
            : message;
        if (m_recordingMode) m_paramPanel->setRecordingStatus(finalMsg, hadOverflow);
        hideLiveRecordingBanner(hadOverflow);
        updateAcquisitionControls();
        if (finite && complete) m_pendingStatsSample = true;
        if (!m_fftDock->isHidden() && currentModel() == m_model && m_model->fftConfig().enabled)
            m_fftPanel->refreshSpectrum();
        if (m_measureVisible) updateMeasurements();
        if (hadOverflow) {
            refreshScopeSummary();
            appendLog(finalMsg);
            showStatusBarWarning(finalMsg, 8000);
            return;
        }
        if (finishProbe) {
            QTimer::singleShot(0, this, &MainWindow::completeAutoSetProbe);
        }
    }
    refreshScopeSummary();
    appendLog(message);
    statusBar()->showMessage(message, complete ? 5000 : 0);
}

void MainWindow::onModelChanged()
{
    if (currentModel() == m_model) m_eyePanel->requestRefresh();
    if (m_running) {
        if (m_finiteAcquisition && m_sessionArchive && m_model->completedCapture().received) {
            for (WaveformWidget *plot : m_plotArea->widgets())
                if (plot) plot->syncViewportToCapture();
        }
        if (m_liveMeasureTimer.isValid() && m_liveMeasureTimer.elapsed() < 120) return;
        m_liveMeasureTimer.start();
    }
    m_pendingStatsSample = true;
    if (m_fftDock && !m_fftDock->isHidden() && currentModel() == m_model && m_model->fftConfig().enabled)
        m_fftPanel->refreshSpectrum();
    if (m_measureVisible) updateMeasurements();
    if (m_stack && m_stack->currentWidget() == m_livePage)
        scheduleSerialDecode();
}

bool MainWindow::isCursorDrivenMeasureMode() const
{
    const MeasurePanel *mp = currentMeasurePanel();
    return mp && (mp->isCursorIntervalMode() || mp->isCursorReadoutMode());
}

void MainWindow::enableTimeCursorForMeasurement()
{
    if (m_cursorDock && m_cursorDock->isHidden()) {
        m_cursorDock->show();
        m_cursorDock->raise();
    }
    syncAnalysisDocks();
    if (WaveformWidget *w = activePlot()) {
        w->ensureDefaultTimeCursorEnabled();
        if (isScopeAll() && currentPlotArea())
            currentPlotArea()->applyCursorState(w->cursorState(), w);
    }
    if (auto *panel = currentParamPanel())
        panel->syncCursorUiFromWidget();
    syncQuickCursorMode();
    updateMeasurements();
}

void MainWindow::updateMeasurements() { fillMeasureTable(); }

QVector<QVector<qint16>> MainWindow::measurementSamples(int ch, WaveformModel *model) const
{
    auto *plot = activePlot();
    if (!plot) return {};
    const MeasurePanel *mp = currentMeasurePanel();
    const int modeIdx = mp ? int(mp->tableMode()) : 0;
    const auto rangeMode = (modeIdx >= 0 && modeIdx <= int(WaveformWidget::MeasureRange::Whole))
        ? static_cast<WaveformWidget::MeasureRange>(modeIdx)
        : WaveformWidget::MeasureRange::Recent;
    const auto &channel = model->channel(ch);
    const auto *ring = channel.ring.get();
    const bool fromRing = !channel.offlineData && ring && ring->available();
    const quint64 end = fromRing && ring->indexed() ? qMax(model->totalPushed(), ring->endPoint())
        : fromRing ? ring->available() : quint64(channel.samples.size());
    const auto range = (rangeMode == WaveformWidget::MeasureRange::Cursors && mp)
        ? plot->pointRangeBetweenCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor(), end, channel.sampleRate)
        : plot->pointRange(rangeMode, end, channel.sampleRate);
    if (range.end <= range.first) return {};
    if (!fromRing) return {channel.samples.mid(int(range.first), int(range.end - range.first))};
    if (!ring->indexed()) {
        const quint64 back = end - range.end;
        QVector<qint16> samples(int(qMin<quint64>(ring->available(), range.end - range.first)));
        samples.resize(int(ring->readWindowBack(samples.data(), quint32(samples.size()), back)));
        return {samples};
    }
    QVector<QVector<qint16>> spans;
    for (const auto &span : ring->pointSpans(range.first, range.end)) {
        QVector<qint16> samples(int(span.end - span.first));
        samples.resize(int(ring->readPoints(samples.data(), span)));
        spans.append(std::move(samples));
    }
    return spans;
}

QVector<double> MainWindow::measurementPhysicalSamples(int ch, WaveformModel *model, double *outRate) const
{
    if (outRate) *outRate = 0.0;
    if (!model || ch < 0 || ch >= model->numChannels()) return {};
    auto *plot = activePlot();
    const auto &cd = model->channel(ch);
    const MeasurePanel *mp = currentMeasurePanel();
    const int modeIdx = mp ? int(mp->tableMode()) : 0;
    const auto rangeMode = (modeIdx >= 0 && modeIdx <= int(WaveformWidget::MeasureRange::Whole))
        ? static_cast<WaveformWidget::MeasureRange>(modeIdx)
        : WaveformWidget::MeasureRange::Recent;

    QVector<double> proc;
    const auto &completed = model->completedCapture();
    if (completed.received && (completed.mask & (1u << ch))) {
        if (model->getProcessedSeries(ch, proc)) {
            if (outRate) *outRate = completed.sampleRate;
            if (!plot) return proc;
            const auto pr = (rangeMode == WaveformWidget::MeasureRange::Cursors && mp)
                ? plot->pointRangeBetweenCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor(),
                                                 quint64(proc.size()), completed.sampleRate)
                : plot->pointRange(rangeMode, quint64(proc.size()), completed.sampleRate);
            if (pr.end <= pr.first) return {};
            return proc.mid(int(pr.first), int(pr.end - pr.first));
        }
        if (!cd.samples.isEmpty()) {
            const int avail = qMin(completed.points, cd.samples.size());
            if (outRate) *outRate = completed.sampleRate;
            const auto pr = plot
                ? ((rangeMode == WaveformWidget::MeasureRange::Cursors && mp)
                    ? plot->pointRangeBetweenCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor(),
                                                     quint64(avail), completed.sampleRate)
                    : plot->pointRange(rangeMode, quint64(avail), completed.sampleRate))
                : WaveformWidget::PointRange{0, quint64(avail)};
            if (pr.end <= pr.first) return {};
            ChannelConditionParams params = cd.conditionParams(
                (completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
            params.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
            params.cardRange = completed.cardRange;
            QVector<double> vals = ScopeDsp::conditionSamples(
                cd.samples.constData() + int(pr.first), int(pr.end - pr.first), params);
            if (model->acqProcessMode() == AcqProcessMode::HiRes)
                vals = ScopeDsp::applyHiRes(vals, qBound(4, vals.size() / 400, 16));
            return vals;
        }
    }

    if (outRate) *outRate = cd.sampleRate;
    const QVector<QVector<qint16>> spans = measurementSamples(ch, model);
    if (spans.isEmpty()) return {};
    int bestIdx = 0;
    for (int i = 1; i < spans.size(); ++i)
        if (spans.at(i).size() > spans.at(bestIdx).size()) bestIdx = i;
    const auto &raw = spans.at(bestIdx);
    const ChannelConditionParams params = cd.conditionParams(cd.hwAcCoupled);
    QVector<double> vals = ScopeDsp::conditionSamples(raw.constData(), raw.size(), params);
    if (model->acqProcessMode() == AcqProcessMode::HiRes)
        vals = ScopeDsp::applyHiRes(vals, qBound(4, vals.size() / 400, 16));
    return vals;
}

MainWindow::Measurement MainWindow::measureSamplesForChannel(int ch, WaveformModel *model) const
{
    Measurement out;
    if (ch == WaveformModel::kMathChannelIndex) {
        double rate = 0.0;
        const QVector<double> vals = model->computeMathSeries(&rate);
        out.result = ScopeDsp::measureChannel(vals, rate);
        out.tip = QStringLiteral("数学通道 M1 · 参与测量 %1 点").arg(out.result.points);
        return out;
    }
    double rate = 0.0;
    const QVector<double> vals = measurementPhysicalSamples(ch, model, &rate);
    out.result = ScopeDsp::measureChannel(vals, rate);
    out.tip = QStringLiteral("参与测量：%1 点").arg(out.result.points);
    return out;
}

void MainWindow::fillMeasureTable()
{
    if (!m_measureVisible) return;
    WaveformModel *model = currentModel();
    MeasurePanel *mp = currentMeasurePanel();
    if (!model || !mp) return;
    auto *plot = activePlot();
    const bool storedReplay = (model == m_replayModel && m_replayBrowser->currentWidget() == m_recordPanel);
    QList<int> chs = storedReplay && plot ? plot->selectedChannels() : displayedChannelsForPlot(model, plot);
    if (!storedReplay && model->mathConfig().enabled)
        chs.append(WaveformModel::kMathChannelIndex);

    const QString tag = activePlot()
        ? QStringLiteral("屏 %1").arg(currentPlotArea()->indexOf(activePlot()) + 1)
        : QString();
    const QString tip = (activePlot() && mp->rangeCombo())
        ? QStringLiteral("屏 %1 · %2").arg(currentPlotArea()->indexOf(activePlot()) + 1)
                                      .arg(mp->rangeCombo()->currentText())
        : tag;
    mp->setScopeTag(tag, tip);

    // 同步当前画布可用时间光标列表（光标之间 / 光标读数模式共用）
    QVector<ActiveTimeCursorInfo> activeCursors;
    QStringList cursorTimeLabels;
    CursorRef lastTouched;
    if (plot && (mp->isCursorIntervalMode() || mp->isCursorReadoutMode())) {
        activeCursors = plot->activeTimeCursors();
        cursorTimeLabels.reserve(activeCursors.size());
        for (const auto &c : activeCursors)
            cursorTimeLabels.append(plot->formatTimeCursorLabel(c, false));
        lastTouched = plot->lastInteractedTimeCursor();
        mp->syncAvailableCursors(activeCursors, cursorTimeLabels, lastTouched);
        if (storedReplay && m_recordPanel && mp->usesCursorPair())
            m_recordPanel->setMeasurementCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor());
    }

    auto findActiveCursor = [&](const CursorRef &ref) -> const ActiveTimeCursorInfo * {
        for (const auto &c : activeCursors)
            if (c.ref == ref) return &c;
        return nullptr;
    };

    // 模式分支 A：光标读数模式（单光标全通道值 / 双光标对比 / 全部激活光标矩阵）
    if (mp->isCursorReadoutMode()) {
        ++m_measurementRevision;
        m_measurementPending = false;
        m_pendingStatsSample = false;

        if (!storedReplay) {
            for (int r = 0; r < WaveformModel::kRefCount; ++r) {
                const auto &ref = model->refWaveform(r);
                if (ref.valid && ref.visible)
                    chs.append(WaveformModel::kMathChannelIndex + 1 + r);
            }
        }

        QVector<ActiveTimeCursorInfo> shownCursors;
        QStringList shownLabels;
        QString metaText;
        QString warnText;
        bool showEnableBtn = false;

        if (!plot || activeCursors.isEmpty()) {
            const bool isXy = plot && plot->xyEnabled();
            metaText = isXy ? QStringLiteral("X-Y 模式") : QStringLiteral("未开启时间光标");
            warnText = isXy
                ? QStringLiteral("当前处于 X-Y 模式，请退出 X-Y 模式后使用时间光标读数")
                : QStringLiteral("当前未开启时间光标（X / XY / 跟踪），无法读取光标所在时刻的全部通道值");
            showEnableBtn = !isXy;
        } else {
            const auto mode = mp->tableMode();
            if (mode == MeasureTableMode::SingleCursor) {
                const auto *c = findActiveCursor(mp->resolvedSingleCursor());
                if (!c) c = &activeCursors.first();
                shownCursors.append(*c);
                const QString fullTime = plot->formatTimeCursorLabel(*c, true);
                shownLabels.append(fullTime);
                metaText = QStringLiteral("%1 · %2").arg(c->shortLabel, fullTime);
                if (c->hasSampleIndex)
                    metaText += QStringLiteral(" · #%1").arg(QLocale().toString(c->sampleIndex));
            } else if (mode == MeasureTableMode::CursorPairCompare) {
                const auto *cA = findActiveCursor(mp->resolvedStartCursor());
                const auto *cB = findActiveCursor(mp->resolvedEndCursor());
                if (!cA) cA = &activeCursors.first();
                if (!cB) cB = &activeCursors.last();
                shownCursors.append(*cA);
                shownCursors.append(*cB);
                shownLabels.append(plot->formatTimeCursorLabel(*cA, false));
                shownLabels.append(plot->formatTimeCursorLabel(*cB, false));
                const double dtSec = (cB->timeMs - cA->timeMs) * 1e-3;
                const double absDtSec = std::fabs(dtSec);
                const QString crossTag = (cA->ref.groupId != cB->ref.groupId) ? QStringLiteral("·跨组") : QString();
                metaText = QStringLiteral("%1→%2%3 · Δt=%4")
                    .arg(cA->shortLabel, cB->shortLabel, crossTag,
                         ScopeDsp::formatSiValue(dtSec, QStringLiteral("s"), 4));
                if (absDtSec > 1e-12)
                    metaText += QStringLiteral(" · 1/|Δt|=%1")
                        .arg(ScopeDsp::formatSiValue(1.0 / absDtSec, QStringLiteral("Hz"), 4));
                if (cA->ref == cB->ref)
                    warnText = QStringLiteral("起点与终点均选为 %1（Δt = 0），可分别选择两条不同光标对比差值")
                        .arg(cA->shortLabel);
            } else {
                shownCursors = activeCursors;
                shownLabels = cursorTimeLabels;
                metaText = QStringLiteral("已激活 %1 条时间光标").arg(activeCursors.size());
            }
        }

        QVector<CursorReadoutRowInput> rows;
        rows.reserve(chs.size());
        for (int ch : chs) {
            CursorReadoutRowInput row;
            row.channel = ch;
            if (ch == WaveformModel::kMathChannelIndex) {
                row.label = QStringLiteral("M1");
                row.color = model->mathConfig().color;
                row.unit = QStringLiteral("V");
            } else if (ch > WaveformModel::kMathChannelIndex &&
                       ch <= WaveformModel::kMathChannelIndex + WaveformModel::kRefCount) {
                const int rIdx = ch - (WaveformModel::kMathChannelIndex + 1);
                const auto &ref = model->refWaveform(rIdx);
                row.label = ref.label.isEmpty() ? QStringLiteral("REF%1").arg(rIdx + 1) : ref.label;
                row.color = ref.color;
                row.unit = ref.unit.isEmpty() ? QStringLiteral("V") : ref.unit;
            } else {
                const auto &cd = model->channel(ch);
                row.label = cd.displayName(ch);
                row.color = cd.color;
                row.unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
            }
            if (plot && !shownCursors.isEmpty()) {
                const bool needSlopeAndT0 = (mp->tableMode() == MeasureTableMode::SingleCursor);
                row.samples.reserve(shownCursors.size());
                for (const auto &c : shownCursors)
                    row.samples.append(plot->sampleChannelAtTimeMs(ch, c.timeMs, needSlopeAndT0));
            }
            rows.append(std::move(row));
        }

        mp->updateCursorReadoutTable(shownCursors, shownLabels, rows, metaText, warnText, showEnableBtn);
        return;
    }

    // 模式分支 B：区间统计模式下，若选“光标之间”，明确展示起止光标摘要与无光标/同光标提示
    if (mp->isCursorIntervalMode()) {
        if (!plot || activeCursors.isEmpty()) {
            const bool isXy = plot && plot->xyEnabled();
            mp->setCursorIntervalMeta(
                isXy ? QStringLiteral("X-Y 模式") : QStringLiteral("未绑定光标"),
                isXy ? QStringLiteral("当前处于 X-Y 模式，无法按时间光标区间统计")
                     : QStringLiteral("当前未开启时间光标（X / XY / 跟踪），无法计算“光标之间”区间统计"),
                !isXy);
        } else {
            const auto *cA = findActiveCursor(mp->resolvedStartCursor());
            const auto *cB = findActiveCursor(mp->resolvedEndCursor());
            if (!cA) cA = &activeCursors.first();
            if (!cB) cB = &activeCursors.last();
            const double dtSec = std::fabs(cB->timeMs - cA->timeMs) * 1e-3;
            const QString crossTag = (cA->ref.groupId != cB->ref.groupId) ? QStringLiteral("·跨组") : QString();
            if (cA->ref == cB->ref) {
                mp->setCursorIntervalMeta(
                    QStringLiteral("%1↔%2 · Δt=0").arg(cA->shortLabel, cB->shortLabel),
                    QStringLiteral("起点与终点均选为 %1（Δt = 0），请分别选择两条不同的时间光标").arg(cA->shortLabel),
                    false);
            } else {
                mp->setCursorIntervalMeta(
                    QStringLiteral("%1↔%2%3 · Δt=%4")
                        .arg(cA->shortLabel, cB->shortLabel, crossTag,
                             ScopeDsp::formatSiValue(dtSec, QStringLiteral("s"), 4)));
            }
        }
    } else {
        mp->setCursorIntervalMeta(QString());
    }

    const bool recordStats = m_pendingStatsSample;

    if (storedReplay) {
        ++m_measurementRevision;
        m_measurementPending = false;
        m_pendingStatsSample = false;
        const auto *record = activePlot() ? activePlot()->replayRecord() : nullptr;
        mp->beginRowCount(chs.size());
        for (int i = 0; i < chs.size(); ++i) {
            const int ch = chs.at(i);
            const auto &cd = model->channel(ch);
            const auto data = m_recordPanel->channelMeasurement(ch);
            ScopeMeasureResult res;
            QString tip;
            if (record && data.points) {
                const double gain = (cd.probe > 0 ? cd.probe : 1.0) * (cd.inverted ? -1.0 : 1.0);
                const double scale = record->info.channelScaleVPerLsb(ch) * gain;
                const double offset = record->info.channelOffsetV(ch) * gain;
                const quint64 statN = data.statPoints ? data.statPoints : data.points;
                res.valid = true;
                res.points = data.points;
                res.minV = qMin(data.minimum * scale, data.maximum * scale) + offset;
                res.maxV = qMax(data.minimum * scale, data.maximum * scale) + offset;
                res.meanV = (double(data.sum) / double(statN)) * scale + offset;
                res.vpp = res.maxV - res.minV;
                res.rmsV = std::sqrt(qMax(0.0, double(data.sumSquares) / double(statN) * scale * scale
                                         + 2 * offset * res.meanV - offset * offset));
                res.acRmsV = std::sqrt(qMax(0.0, res.rmsV * res.rmsV - res.meanV * res.meanV));
                res.freqHz = data.frequency;
                res.periodSec = data.frequency > 0.0 ? 1.0 / data.frequency : 0.0;
                if (data.overviewFast) {
                    tip = QStringLiteral("全景快速测量：%1 点（极值精确，采样 %2 点统计均值/RMS/频率）")
                        .arg(data.points).arg(statN);
                }
            }
            mp->updateRow(i, ch, cd.displayName(ch), cd.color, cd.unit, res, recordStats, tip);
        }
        return;
    }

    const bool wantDual = mp->dualEnabled();

    if (m_measurementInFlight && m_running && !m_finiteAcquisition &&
        m_measuredModel == model && m_measuredChannels == chs &&
        m_workerMeasureRange == (m_measureRangeCombo ? m_measureRangeCombo->currentIndex() : 0)) {
        m_measurementPending = true;
        return;
    }
    ++m_measurementRevision;
    m_measurementPending = false;
    qint64 storedPoints = 0;
    const int range = mp->rangeCombo() ? mp->rangeCombo()->currentIndex() : 0;
    const auto &completed = model->completedCapture();
    for (int ch : chs) {
        if (ch == WaveformModel::kMathChannelIndex) continue;
        const auto &channel = model->channel(ch);
        const auto available = (completed.received && (completed.mask & (1u << ch)))
            ? qMin(completed.points, channel.samples.size())
            : (channel.offlineData ? channel.samples.size()
                                   : (channel.ring ? int(channel.ring->available()) : 0));
        const double chRate = (completed.received && (completed.mask & (1u << ch)))
            ? double(completed.sampleRate) : channel.sampleRate;
        const qint64 recentCap = qint64(WaveformWidget::recentMeasurePointCount(chRate));
        storedPoints += range == 0 ? qMin<qint64>(available, recentCap) : available;
    }

    if (storedPoints > 16384 || wantDual) {
        if (m_measurementInFlight) {
            m_measurementPending = true;
            return;
        }
        const int modeIdx = int(mp->tableMode());
        const auto rangeMode = (modeIdx >= 0 && modeIdx <= int(WaveformWidget::MeasureRange::Whole))
            ? static_cast<WaveformWidget::MeasureRange>(modeIdx)
            : WaveformWidget::MeasureRange::Recent;
        const AcqProcessMode procMode = model->acqProcessMode();

        struct ChannelMeasureSnap {
            bool isMath = false;
            QVector<double> phys;      // 仅用于 Math 或已缓存 processedSamples（隐式共享 O(1)）
            int physOffset = 0;
            int physCount = 0;
            QVector<qint16> raw;       // 原始样点（隐式共享 O(1) 零拷贝）
            int rawOffset = 0;
            int rawCount = 0;
            ChannelConditionParams cparams;
            AcqProcessMode procMode = AcqProcessMode::Sample;
            double sampleRate = 0.0;
        };

        auto snapshotChannel = [&](int ch) -> ChannelMeasureSnap {
            ChannelMeasureSnap snap;
            snap.procMode = procMode;
            if (ch == WaveformModel::kMathChannelIndex) {
                snap.isMath = true;
                snap.phys = model->computeMathSeries(&snap.sampleRate);
                snap.physOffset = 0;
                snap.physCount = snap.phys.size();
                return snap;
            }
            if (ch < 0 || ch >= model->numChannels()) return snap;
            const auto &cd = model->channel(ch);
            if (completed.received && (completed.mask & (1u << ch))) {
                snap.sampleRate = completed.sampleRate;
                QVector<double> proc;
                if (model->getProcessedSeries(ch, proc)) {
                    const auto pr = plot
                        ? ((rangeMode == WaveformWidget::MeasureRange::Cursors && mp)
                            ? plot->pointRangeBetweenCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor(),
                                                             quint64(proc.size()), completed.sampleRate)
                            : plot->pointRange(rangeMode, quint64(proc.size()), completed.sampleRate))
                        : WaveformWidget::PointRange{0, quint64(proc.size())};
                    if (pr.end > pr.first) {
                        snap.phys = std::move(proc);
                        snap.physOffset = int(pr.first);
                        snap.physCount = int(pr.end - pr.first);
                    }
                    return snap;
                }
                if (!cd.samples.isEmpty()) {
                    const int avail = qMin(completed.points, cd.samples.size());
                    const auto pr = plot
                        ? ((rangeMode == WaveformWidget::MeasureRange::Cursors && mp)
                            ? plot->pointRangeBetweenCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor(),
                                                             quint64(avail), completed.sampleRate)
                            : plot->pointRange(rangeMode, quint64(avail), completed.sampleRate))
                        : WaveformWidget::PointRange{0, quint64(avail)};
                    if (pr.end > pr.first) {
                        snap.raw = cd.samples; // O(1) 隐式共享，零拷贝
                        snap.rawOffset = int(pr.first);
                        snap.rawCount = int(pr.end - pr.first);
                        snap.cparams = cd.conditionParams(
                            (completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
                        snap.cparams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
                        snap.cparams.cardRange = completed.cardRange;
                    }
                }
                return snap;
            }

            snap.sampleRate = cd.sampleRate;
            snap.cparams = cd.conditionParams(cd.hwAcCoupled);
            const auto *ring = cd.ring.get();
            const bool fromRing = !cd.offlineData && ring && ring->available();
            const quint64 end = fromRing && ring->indexed() ? qMax(model->totalPushed(), ring->endPoint())
                : fromRing ? ring->available() : quint64(cd.samples.size());
            if (!plot || end == 0) return snap;
            const auto pr = (rangeMode == WaveformWidget::MeasureRange::Cursors && mp)
                ? plot->pointRangeBetweenCursors(mp->resolvedStartCursor(), mp->resolvedEndCursor(), end, cd.sampleRate)
                : plot->pointRange(rangeMode, end, cd.sampleRate);
            if (pr.end <= pr.first) return snap;
            if (!fromRing) {
                snap.raw = cd.samples; // O(1) 隐式共享，零拷贝
                snap.rawOffset = int(pr.first);
                snap.rawCount = int(pr.end - pr.first);
            } else {
                const QVector<QVector<qint16>> spans = measurementSamples(ch, model);
                if (!spans.isEmpty()) {
                    int bestIdx = 0;
                    for (int i = 1; i < spans.size(); ++i)
                        if (spans.at(i).size() > spans.at(bestIdx).size()) bestIdx = i;
                    snap.raw = spans.at(bestIdx);
                    snap.rawOffset = 0;
                    snap.rawCount = snap.raw.size();
                }
            }
            return snap;
        };

        QVector<ChannelMeasureSnap> inputs;
        inputs.reserve(chs.size());
        for (int ch : chs) inputs.append(snapshotChannel(ch));

        ChannelMeasureSnap dualA, dualB;
        if (wantDual) {
            dualA = snapshotChannel(mp->dualChannelA());
            dualB = snapshotChannel(mp->dualChannelB());
        }

        const quint32 metricMask = mp->enabledMetricMask();
        m_measuredModel = model;
        m_measuredChannels = chs;
        m_workerRevision = m_measurementRevision;
        m_workerMeasureRange = range;
        m_measurementInFlight = true;
        m_measurementWorker.setFuture(QtConcurrent::run(ScopeThreadPools::computePool(),
            [inputs, wantDual, dualA, dualB, metricMask]() -> MeasureBatchResult {
                auto materialize = [](const ChannelMeasureSnap &s) -> QVector<double> {
                    if (s.physCount > 0 && s.physOffset >= 0 && s.physOffset + s.physCount <= s.phys.size()) {
                        if (s.physOffset == 0 && s.physCount == s.phys.size()) return s.phys;
                        return s.phys.mid(s.physOffset, s.physCount);
                    }
                    if (s.rawCount > 0 && s.rawOffset >= 0 && s.rawOffset + s.rawCount <= s.raw.size()) {
                        QVector<double> vals = ScopeDsp::conditionSamples(
                            s.raw.constData() + s.rawOffset, s.rawCount, s.cparams);
                        if (s.procMode == AcqProcessMode::HiRes)
                            vals = ScopeDsp::applyHiRes(vals, qBound(4, vals.size() / 400, 16));
                        return vals;
                    }
                    return {};
                };

                auto measureOne = [&](const ChannelMeasureSnap &in) -> Measurement {
                    ScopeMeasureResult res;
                    if (in.physCount == 0 && in.rawCount > 0 && in.rawOffset >= 0 &&
                        in.rawOffset + in.rawCount <= in.raw.size() &&
                        in.cparams.bwLimitHz == 0 && in.procMode != AcqProcessMode::HiRes) {
                        res = ScopeDsp::measureChannelRaw(in.raw.constData() + in.rawOffset,
                                                          in.rawCount, in.cparams, in.sampleRate, metricMask);
                    } else {
                        const QVector<double> vals = materialize(in);
                        res = ScopeDsp::measureChannel(vals, in.sampleRate, metricMask);
                    }
                    const QString tip = in.isMath
                        ? QStringLiteral("数学通道 M1 · 参与测量 %1 点").arg(res.points)
                        : QStringLiteral("参与测量：%1 点").arg(res.points);
                    return {res, tip};
                };

                MeasureBatchResult batch;
                const int nIn = inputs.size();
                batch.rows.resize(nIn);
                const int workers = (nIn >= 2) ? qMin(nIn, qBound(1, QThread::idealThreadCount() / 2, 4)) : 1;
                if (workers <= 1) {
                    for (int i = 0; i < nIn; ++i)
                        batch.rows[i] = measureOne(inputs.at(i));
                } else {
                    std::atomic<int> nextIdx{0};
                    std::vector<std::thread> threads;
                    threads.reserve(size_t(workers - 1));
                    for (int t = 0; t < workers - 1; ++t) {
                        threads.emplace_back([&]() {
                            for (;;) {
                                const int idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                                if (idx >= nIn) break;
                                batch.rows[idx] = measureOne(inputs.at(idx));
                            }
                        });
                    }
                    for (;;) {
                        const int idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= nIn) break;
                        batch.rows[idx] = measureOne(inputs.at(idx));
                    }
                    for (auto &th : threads) th.join();
                }
                if (wantDual) {
                    batch.hasDual = true;
                    const QVector<double> a = materialize(dualA);
                    const QVector<double> b = materialize(dualB);
                    const double rate = dualA.sampleRate > 0.0 ? dualA.sampleRate : dualB.sampleRate;
                    batch.dual = ScopeDsp::measureDual(a, b, rate);
                }
                return batch;
            }));
        return;
    }

    m_pendingStatsSample = false;
    mp->beginRowCount(chs.size());
    for (int i = 0; i < chs.size(); ++i) {
        const int ch = chs.at(i);
        const Measurement m = measureSamplesForChannel(ch, model);
        const bool isMath = (ch == WaveformModel::kMathChannelIndex);
        const QString label = isMath ? QStringLiteral("M1") : model->channel(ch).displayName(ch);
        const QColor col = isMath ? model->mathConfig().color : model->channel(ch).color;
        const QString unit = isMath ? QStringLiteral("V") : model->channel(ch).unit;
        mp->updateRow(i, ch, label, col, unit, m.result, recordStats, m.tip);
    }
}

void MainWindow::showChannelPanel(bool visible)
{
    if (m_channelsDock) {
        m_channelsDock->setVisible(visible);
        if (visible) m_channelsDock->raise();
    }
}

void MainWindow::setCursorMode(int mode)
{
    const auto cursorMode = static_cast<WaveformWidget::CursorMode>(qBound(0, mode, 4));
    if (isScopeAll()) {
        if (WaveformWidget *w = activePlot()) {
            w->setCursorMode(cursorMode);
            currentPlotArea()->applyCursorState(w->cursorState(), w);
        } else {
            currentPlotArea()->applyCursorMode(cursorMode);
        }
    } else if (WaveformWidget *w = activePlot()) {
        w->setCursorMode(cursorMode);
    }
    if (isCursorDrivenMeasureMode()) updateMeasurements();
}

void MainWindow::changeSplitMode(PlotArea::Mode mode)
{
    const bool live = m_stack->currentWidget() == m_livePage;
    currentPlotArea()->setMode(mode);
    if (live) syncTriggerReferenceToPlots(false);
    refreshScopeSummary();
    if (live && canLiveReconfigure()) scheduleLiveReconfigure();
}

WaveformWidget *MainWindow::activePlot() const { return currentPlotArea()->activeWidget(); }
PlotArea *MainWindow::currentPlotArea() const {
    return (m_stack->currentWidget() == m_livePage) ? m_plotArea : m_replayPlotArea;
}
ParameterPanel *MainWindow::currentParamPanel() const {
    return (m_stack->currentWidget() == m_livePage) ? m_paramPanel : m_replayParamPanel;
}
WaveformModel *MainWindow::currentModel() const {
    return (m_stack->currentWidget() == m_livePage) ? m_model : m_replayModel;
}
MeasurePanel *MainWindow::currentMeasurePanel() const {
    return (m_stack->currentWidget() == m_livePage) ? m_measurePanel : m_replayMeasurePanel;
}
ProtocolPanel *MainWindow::currentProtocolPanel() const {
    return (m_stack && m_stack->currentWidget() == m_replayPage) ? m_replayProtocolPanel : m_protocolPanel;
}
FftPanel *MainWindow::currentFftPanel() const {
    return (m_stack->currentWidget() == m_livePage) ? m_fftPanel : m_replayFftPanel;
}

bool MainWindow::isScopeAll() const { return currentParamPanel()->scopeAll(); }

double MainWindow::activeTimeScaleMs() const
{
    if (m_plotArea && m_plotArea->activeWidget())
        return m_plotArea->activeWidget()->timeScaleMs();
    return 0.05;
}

void MainWindow::refreshFocusVerticalUi()
{
    WaveformWidget *w = activePlot();
    WaveformModel *model = currentModel();
    if (!w || !model || !m_quickBar) return;

    const bool live = (model == m_model);
    const int fch = w->focusChannel();
    QString unit = QStringLiteral("V");
    if (fch == WaveformModel::kMathChannelIndex) {
        unit = QStringLiteral("V");
    } else if (fch >= 0 && fch < model->numChannels()) {
        unit = model->channel(fch).unit;
    }

    QList<QPair<int, QPair<QString, QColor>>> chList;
    const QList<int> shown = w->isRecordReplay()
        ? w->selectedChannels()
        : displayedChannelsForPlot(model, w);
    QSet<int> added;
    for (int ch : shown) {
        if (ch < 0 || ch >= model->numChannels()) continue;
        const auto &cd = model->channel(ch);
        chList.append({ch, {cd.displayName(ch), cd.color}});
        added.insert(ch);
    }
    if (!w->isRecordReplay()) {
        for (int ch : model->enabledChannels()) {
            if (added.contains(ch)) continue;
            const auto &cd = model->channel(ch);
            chList.append({ch, {cd.displayName(ch), cd.color}});
            added.insert(ch);
        }
        if (model->mathConfig().enabled) {
            const auto &mc = model->mathConfig();
            chList.append({WaveformModel::kMathChannelIndex, {QStringLiteral("M1"), mc.color}});
            added.insert(WaveformModel::kMathChannelIndex);
        }
    }
    if (!added.contains(fch)) {
        if (fch == WaveformModel::kMathChannelIndex)
            chList.append({fch, {QStringLiteral("M1"), model->mathConfig().color}});
        else if (fch >= 0 && fch < model->numChannels())
            chList.append({fch, {model->channel(fch).displayName(fch), model->channel(fch).color}});
    }
    if (live && m_channelSidebar && fch >= 0 && fch < model->numChannels())
        m_channelSidebar->setPerChannelVerticalEnabled(w->perChannelVertical());

    m_quickBar->syncVertical(fch, chList, unit,
                             w->effectiveVerticalScale(fch),
                             w->effectiveVerticalOffset(fch),
                             w->perChannelVertical());
    if (m_vertStackedBtn && m_vertCoaxBtn) {
        const QSignalBlocker b1(m_vertStackedBtn);
        const QSignalBlocker b2(m_vertCoaxBtn);
        m_vertStackedBtn->setChecked(w->perChannelVertical());
        m_vertCoaxBtn->setChecked(!w->perChannelVertical());
    }
    syncAxisScaleControls();
}

void MainWindow::applyTimeBaseMs(double ms)
{
    PlotArea *area = currentPlotArea();
    if (!area) return;
    const bool live = (area == m_plotArea);
    if (isScopeAll()) area->applyTimeScale(ms);
    else if (WaveformWidget *w = area->activeWidget()) w->setTimeScaleMs(ms);
    if (live && m_autoRollEnabled && !m_recordingMode) {
        for (WaveformWidget *p : m_plotArea->widgets()) p->setRollActive(!triggeredAcquisition());
        updateAcquisitionControls();
    }
    refreshScopeSummary();
    refreshQuickBarHorizontalUi();
    if (live && !m_recordingMode) updateCaptureTiming();
    if (live && canLiveReconfigure()) {
        int keepLen = 0, keepOff = 0;
        if ((m_finiteAcquisition && !m_recordingMode && !activeHardwareCoversScopeView(keepLen, keepOff)) ||
            (!m_singleCapture && m_finiteAcquisition != triggeredAcquisition())) {
            scheduleLiveReconfigure();
        }
    }
}

void MainWindow::applyHorizontalOffsetMs(double offsetMs)
{
    PlotArea *area = currentPlotArea();
    if (!area) return;
    WaveformWidget *w = area->activeWidget();
    if (!w) return;
    w->setHorizontalPositionMs(offsetMs);
    if (isScopeAll() || m_timeLinkedAreas.contains(area))
        area->applyTimeView(w->timeScaleMs(), w->timeOffsetMs());
    refreshQuickBarHorizontalUi();
    if (area == m_plotArea && !m_recordingMode) {
        updateCaptureTiming();
        int keepLen = 0, keepOff = 0;
        if (canLiveReconfigure() && m_finiteAcquisition && !activeHardwareCoversScopeView(keepLen, keepOff))
            scheduleLiveReconfigure();
    }
}

void MainWindow::applyActiveVerticalScale(double vdiv, bool forceUnified)
{
    PlotArea *area = currentPlotArea();
    WaveformModel *model = currentModel();
    WaveformWidget *w = area ? area->activeWidget() : nullptr;
    if (!area || !w || !model) return;

    if (forceUnified || !w->perChannelVertical()) {
        if (isScopeAll()) area->applyVerticalScale(vdiv);
        else w->setVerticalScale(vdiv);
    } else {
        const int fch = w->focusChannel();
        if (fch >= 0 && fch < model->numChannels()) {
            model->setChannelDisplayScale(fch, vdiv);
            if (model == m_model && m_channelSidebar) m_channelSidebar->syncFromModel();
        } else if (fch == WaveformModel::kMathChannelIndex) {
            MathConfig mc = model->mathConfig();
            mc.scalePerDiv = vdiv;
            model->setMathConfig(mc);
        }
        w->clearPersistence();
        w->update();
    }
    refreshFocusVerticalUi();
    refreshScopeSummary();
}

void MainWindow::applyActiveVerticalOffset(double off, bool forceUnified)
{
    PlotArea *area = currentPlotArea();
    WaveformModel *model = currentModel();
    WaveformWidget *w = area ? area->activeWidget() : nullptr;
    if (!area || !w || !model) return;

    if (forceUnified || !w->perChannelVertical()) {
        if (isScopeAll()) {
            for (auto *pw : area->widgets())
                if (pw) pw->setVerticalOffsetV(-off);
        } else {
            w->setVerticalOffsetV(-off);
        }
    } else {
        const int fch = w->focusChannel();
        if (fch >= 0 && fch < model->numChannels()) {
            model->setChannelDisplayOffset(fch, off);
            if (model == m_model && m_channelSidebar) m_channelSidebar->syncFromModel();
        } else if (fch == WaveformModel::kMathChannelIndex) {
            MathConfig mc = model->mathConfig();
            mc.offsetVal = off;
            model->setMathConfig(mc);
        }
        w->clearPersistence();
        w->update();
    }
    refreshFocusVerticalUi();
    refreshScopeSummary();
}

void MainWindow::syncAxisScaleControls()
{
    WaveformWidget *w = activePlot();
    WaveformModel *model = currentModel();
    if (!w || !model) return;

    const bool live = (model == m_model);
    const int fch = w->focusChannel();
    QString unit = QStringLiteral("V");
    QString targetLbl = QStringLiteral("CH0");
    if (fch == WaveformModel::kMathChannelIndex) {
        targetLbl = QStringLiteral("M1");
    } else if (fch >= 0 && fch < model->numChannels()) {
        const auto &cd = model->channel(fch);
        if (!cd.unit.isEmpty()) unit = cd.unit;
        targetLbl = w->formatAnalogChannelLabel(fch);
    }

    const double hMs = w->timeScaleMs();
    const double hPos = w->horizontalPositionMs();
    const double vDiv = w->effectiveVerticalScale(fch);
    const double vOff = w->effectiveVerticalOffset(fch);
    const bool perCh = w->perChannelVertical();

    if (live && m_channelSidebar)
        m_channelSidebar->syncCoaxVertical(w->verticalScale(), -w->verticalOffsetV(), unit);

    if (ParameterPanel *panel = live ? m_paramPanel : m_replayParamPanel)
        panel->syncAxisScaleUi(hMs, hPos, vDiv, vOff, perCh, targetLbl, unit);

    if (m_axisScaleFlyout && m_axisScaleFlyout->isVisible())
        m_axisScaleFlyout->syncValues(hMs, hPos, vDiv, vOff, perCh, targetLbl, unit);
}

void MainWindow::showAxisScaleFlyout(WaveformWidget *plot, bool focusVertical)
{
    if (!m_axisScaleFlyout || !plot) return;
    if (m_axisScaleFlyout->isVisible()) {
        m_axisScaleFlyout->hide();
        return;
    }
    WaveformModel *model = currentModel();
    if (!model) return;
    const int fch = plot->focusChannel();
    QString unit = QStringLiteral("V");
    QString targetLbl = QStringLiteral("CH0");
    if (fch == WaveformModel::kMathChannelIndex) {
        targetLbl = QStringLiteral("M1");
    } else if (fch >= 0 && fch < model->numChannels()) {
        const auto &cd = model->channel(fch);
        if (!cd.unit.isEmpty()) unit = cd.unit;
        targetLbl = plot->formatAnalogChannelLabel(fch);
    }
    m_axisScaleFlyout->syncValues(plot->timeScaleMs(), plot->horizontalPositionMs(),
                                  plot->effectiveVerticalScale(fch),
                                  plot->effectiveVerticalOffset(fch),
                                  plot->perChannelVertical(), targetLbl, unit);
    m_axisScaleFlyout->adjustSize();

    const QRect anchor = (focusVertical && plot->vBadgeRect().isValid())
        ? plot->vBadgeRect()
        : (plot->hBadgeRect().isValid() ? plot->hBadgeRect() : QRect(plot->width() - 340, 26, 120, 20));
    QPoint pos = plot->mapToGlobal(QPoint(anchor.right() - m_axisScaleFlyout->width(), anchor.bottom() + 4));
    if (QScreen *scr = QApplication::screenAt(plot->mapToGlobal(anchor.center()))) {
        const QRect avail = scr->availableGeometry();
        pos.setX(qBound(avail.left() + 4, pos.x(), avail.right() - m_axisScaleFlyout->width() - 4));
        if (pos.y() + m_axisScaleFlyout->height() > avail.bottom())
            pos.setY(qMax(avail.top() + 4, plot->mapToGlobal(anchor.topLeft()).y() - m_axisScaleFlyout->height() - 4));
    }
    m_axisScaleFlyout->move(pos);
    m_axisScaleFlyout->show();
    m_axisScaleFlyout->raise();
    m_axisScaleFlyout->focusField(focusVertical);
}

void MainWindow::refreshQuickBarHorizontalUi()
{
    WaveformWidget *w = activePlot();
    if (!w || !m_quickBar) return;
    m_quickBar->syncHorizontal(w->timeScaleMs(), w->horizontalPositionMs(),
                               w->zoomEnabled(), w->zoomFactor());
    if (m_sessionZoomBtn) {
        const QSignalBlocker b(m_sessionZoomBtn);
        m_sessionZoomBtn->setChecked(w->zoomEnabled());
        m_sessionZoomBtn->setText(w->zoomEnabled()
            ? QStringLiteral("Zoom %1×").arg(w->zoomFactor(), 0, 'g', 3)
            : QStringLiteral("Zoom"));
    }
    syncAxisScaleControls();
}

void MainWindow::refreshQuickBarTriggerUi()
{
    WaveformModel *model = currentModel();
    WaveformWidget *w = activePlot();
    if (!model || !m_quickBar) return;
    const bool live = (model == m_model);
    m_quickBar->setTriggerChannelCount(live ? m_deviceAnalogChannels : model->numChannels());
    const int src = qBound(0, model->trigSource(), model->numChannels() - 1);
    const double chScale = w ? w->effectiveVerticalScale(src) : 1.0;
    m_quickBar->syncTrigger(static_cast<int>(model->trigMode()),
                            model->trigSource(),
                            static_cast<int>(model->trigEdge()),
                            model->trigLevel(),
                            model->pulseMinUs(),
                            model->pulseMaxUs(),
                            chScale);
    m_quickBar->setTrigStateText(live ? effectiveTrigStateText() : QStringLiteral("REPLAY"));
}

void MainWindow::syncRefButtonsUi()
{
    if (m_model && m_paramPanel) {
        for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
            const auto &ref = m_model->refWaveform(slot);
            m_paramPanel->syncRefUi(slot, ref.valid, ref.visible, ref.label);
        }
    }
    if (m_replayModel && m_replayParamPanel) {
        for (int slot = 0; slot < WaveformModel::kRefCount; ++slot) {
            const auto &ref = m_replayModel->refWaveform(slot);
            m_replayParamPanel->syncRefUi(slot, ref.valid, ref.visible, ref.label);
        }
    }
}

void MainWindow::refreshScopeSummary()
{
    if (!m_screenChannelButton) return;
    auto *area = currentPlotArea();
    const bool live = area == m_plotArea;
    const bool multiScreen = area->mode() != PlotArea::Single;
    const int index = area->indexOf(area->activeWidget());
    m_screenChannelButton->setVisible(live && multiScreen);
    m_screenChannelButton->setEnabled(live && multiScreen);
    m_screenChannelButton->setText(QStringLiteral("屏%1通道").arg(index + 1));
    m_screenChannelButton->setToolTip((m_running && m_sessionArchive)
        ? QStringLiteral("存储记录运行中：可切换本次已预览的通道")
        : QStringLiteral("为活动屏勾选显示通道"));
    const QSignalBlocker splitSignals(m_splitCombo);
    m_splitCombo->setCurrentIndex(area->mode());
    m_splitCombo->setEnabled(true);
    const QSignalBlocker scopeSignals(m_scopeCombo);
    m_scopeCombo->setCurrentIndex(isScopeAll() ? 1 : m_timeLinkedAreas.contains(area) ? 2 : 0);
    m_scopeCombo->setVisible(multiScreen);
    if (live && !m_recordingMode) updateCaptureTiming();
}

void MainWindow::broadcastWidgetState(WaveformWidget *src)
{
    if (!src) return;
    PlotArea *area = currentPlotArea();
    if (!area) return;
    for (WaveformWidget *w : area->widgets()) {
        if (w && w != src) {
            w->setView(src->timeScaleMs(), src->verticalScale(),
                       src->timeOffsetMs(), src->verticalOffsetV());
            w->setTriggerLevel(src->triggerLevel());
        }
    }
    area->applyCursorState(src->cursorState(), src);
}

bool MainWindow::prepareAcquisitionConfig(bool finite, bool repeat, AcquisitionController::DataMode mode,
                                          ch_cfg_t &channels, module_cfg_t &module, uint32_t &uploadMask,
                                          AcqExtConfig &ext, bool force)
{
    static const uint16_t clocks[] = {FRAME_CLK_1MHZ, FRAME_CLK_500KHZ, FRAME_CLK_250KHZ,
        FRAME_CLK_100KHZ, FRAME_CLK_50KHZ, FRAME_CLK_25KHZ, FRAME_CLK_10KHZ, FRAME_CLK_5KHZ};
    const double rateHz = selectedSampleRateHz();
    if (rateHz <= 0.0) return false;

    channels = {};
    module = {};
    ext = {};
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        const ChannelData &channel = m_model->channel(ch);
        channels.range_code[ch] = rangeVppToCode(channel.configuredRangeV);
        if (channel.enabled) channels.enable_mask |= (1u << ch);
        if (channel.coupling == CouplingMode::AC) ext.acMask |= (1u << ch);
        if (channel.coupling == CouplingMode::GND) ext.gndMask |= (1u << ch);
        if (channel.imp50Ohm) ext.imp50OhmMask |= (1u << ch);
    }
    uploadMask = channels.enable_mask & m_plotArea->combinedChannelMask();
    if (!channels.enable_mask) {
        showStatusBarWarning(QStringLiteral("请启用至少一路采集通道"));
        return false;
    }
    if (mode == AcquisitionController::DataMode::Network && !uploadMask) {
        showStatusBarWarning(QStringLiteral("请显示至少一路已启用的采集通道"));
        return false;
    }

    const int source = m_model->trigSource();
    const bool pulseMode = (m_model->trigMode() == TrigMode::PulseWidth);
    const bool channelTrigger = finite && !m_autoSetProbeActive &&
                                (m_model->trigMode() == TrigMode::Channel || pulseMode);
    if (channelTrigger && !force) {
        const int maxTrigCh = qMin(m_model->numChannels(), m_deviceAnalogChannels) - 1;
        if (source < 0 || source > maxTrigCh || !(channels.enable_mask & (1u << source))) {
            showStatusBarWarning(QStringLiteral("通道触发源须为已启用的 CH0 至 CH%1").arg(maxTrigCh));
            return false;
        }
        if (m_model->trigEdge() == TrigEdge::Both) {
            showStatusBarWarning(QStringLiteral("设备通道触发支持上升沿或下降沿"));
            return false;
        }
        const auto &trigCd = m_model->channel(source);
        const double probeFactor = qMax(1e-6, trigCd.probe);
        const double pinVolt = m_model->trigLevel() / probeFactor;
        if (qAbs(pinVolt) > trigCd.configuredRangeV) {
            showStatusBarWarning(QStringLiteral("触发电平换算后超出 CH%1 的 ±%2 %3 等效范围")
                                     .arg(source)
                                     .arg(trigCd.configuredRangeV * probeFactor, 0, 'g', 4)
                                     .arg(trigCd.unit));
            return false;
        }
    }

    const auto &trigCd = m_model->channel(qBound(0, source, m_model->numChannels() - 1));
    const double trigSign = trigCd.inverted ? -1.0 : 1.0;
    const double pinLevelV = (m_model->trigLevel() * trigSign) / qMax(1e-6, trigCd.probe);
    if (channelTrigger) module.trg_level_uv = qRound(pinLevelV * 1000000.0);

    module.acq_mode = finite ? 0 : 1;
    module.trg_mode = channelTrigger ? FRAME_TRIGGER_NORMAL : FRAME_TRIGGER_SOFTWARE;
    const bool automatic = (m_running ? m_sessionRecordingMode : m_recordingMode)
        ? m_storageAutoTrigger : m_scopeAutoTrigger;
    if (channelTrigger && repeat && automatic && m_comm->supportsAutoForce())
        module.trg_mode = FRAME_TRIGGER_AUTO;

    module.trg_ch = static_cast<uint8_t>(source);
    bool pinPositive = (m_model->trigEdge() != TrigEdge::Falling);
    if (trigCd.inverted) pinPositive = !pinPositive;

    if (pulseMode && finite) {
        if (m_comm->supportsExtTrigger())
            module.trg_edge = pinPositive ? FRAME_TRIG_EDGE_POS_PULSE : FRAME_TRIG_EDGE_NEG_PULSE;
        else
            module.trg_edge = pinPositive ? FRAME_TRIG_EDGE_RISING : FRAME_TRIG_EDGE_FALLING;
        ext.pulseWidthMode = true;
        ext.pulsePositive = (m_model->trigEdge() != TrigEdge::Falling);
    } else {
        module.trg_edge = pinPositive ? FRAME_TRIG_EDGE_RISING : FRAME_TRIG_EDGE_FALLING;
    }

    ext.autoPolicy = automatic;
    ext.userTrigLevel = m_model->trigLevel();
    ext.pulseBot01Us = quint16(qBound(1, qRound(m_model->pulseMinUs() * 10.0), 65535));
    ext.pulseTop01Us = quint16(qBound(int(ext.pulseBot01Us), qRound(m_model->pulseMaxUs() * 10.0), 65535));
    ext.holdoffUs = quint32(qBound(0.0, m_model->trigHoldoffMs() * 1000.0, 10000000.0));

    ext.sampleRateHz = quint32(qRound64(rateHz));
    ext.useBoardFrontendCmd = m_hasBoardCaps &&
        ((m_boardCaps.cap_flags & (FRAME_BOARD_CAP_GND_COUPLING | FRAME_BOARD_CAP_IMP_50OHM)) != 0);
    ext.useSampleRateHzCmd = m_hasBoardCaps &&
        ((m_boardCaps.cap_flags & FRAME_BOARD_CAP_RATE_HZ_CMD) != 0);

    module.clk_mask = 0;
    for (int i = 0; i < 8; ++i) {
        if (std::fabs(rateHz - kSampleRates[i]) < 0.5) {
            module.clk_mask = clocks[i];
            break;
        }
    }
    module.upload_pts = 8192;
    if (finite) {
        const double unitMs = kPointsPerUnit * 1000.0 / rateHz;
        const int maxUnits = maximumCaptureUnits(uploadMask);
        if (!m_recordingMode) {
            int keepLen = 0, keepOff = 0;
            if (activeHardwareCoversScopeView(keepLen, keepOff)) {
                module.sample_len_k = quint32(keepLen);
                module.post_trg_k = keepOff;
            } else {
                const double hPosMs = (m_plotArea && m_plotArea->activeWidget())
                    ? m_plotArea->activeWidget()->desiredHorizontalPositionMs() : 0.0;
                const int fixedDepth = selectedScopeMemDepthUnits();
                const int repeatCap = repeat ? scopeRepeatCapUnits() : 0;
                const int planMaxUnits = fixedDepth > 0
                    ? qMin(maxUnits, fixedDepth)
                    : (repeatCap > 0 ? qMin(maxUnits, repeatCap) : maxUnits);
                int len = 1;
                int off = 0;
                bool clamped = false;
                computeScopeCapturePlan(activeTimeScaleMs(), hPosMs, unitMs, planMaxUnits,
                                        maximumPretriggerUnits(planMaxUnits),
                                        fixedDepth > 0 ? planMaxUnits : 0, len, off, clamped);
                Q_UNUSED(clamped);
                module.sample_len_k = quint32(len);
                module.post_trg_k = off;
            }
        } else {
            module.sample_len_k = captureUnits(m_captureDuration->value(), unitMs, maxUnits);
            module.post_trg_k = captureOffsetUnits(m_triggerOffset->value(), unitMs, int(module.sample_len_k),
                                                   maximumPretriggerUnits(maxUnits));
        }
    }
    return true;
}

quint32 MainWindow::deviceMaxCaptureUnits() const
{
    return (m_hasBoardCaps && m_boardCaps.max_sample_len_k > 0)
        ? m_boardCaps.max_sample_len_k
        : (m_comm->supportsLongCapture() ? FRAME_CAPTURE_MAX_UNITS : 1024u);
}

int MainWindow::maximumCaptureUnits(quint32 visibleMask) const
{
    const quint32 deviceUnits = deviceMaxCaptureUnits();
    return int(qMin(deviceUnits, AcquisitionController::rawHistoryCapacity(visibleMask) / kPointsPerUnit));
}

int MainWindow::maximumPretriggerUnits(int maxCaptureUnits) const
{
    const quint32 devPre = FRAME_CAPTURE_MAX_PRETRIGGER_FOR(deviceMaxCaptureUnits());
    const int capPre = qMax(0, maxCaptureUnits - 1);
    return qMin(int(devPre), capPre);
}

int MainWindow::selectedScopeMemDepthUnits() const
{
    return m_memDepthCombo ? qMax(0, m_memDepthCombo->currentData().toInt()) : 0;
}

int MainWindow::scopeRepeatCapUnits() const
{
    if (!m_memDepthCombo) return 0;
    const int val = m_memDepthCombo->currentData().toInt();
    return val < 0 ? -val : 0;
}

int MainWindow::selectedScopeTrigPosPercent() const
{
    return m_trigPosCombo ? qBound(10, m_trigPosCombo->currentData().toInt(), 90) : 50;
}

void MainWindow::syncTriggerReferenceToPlots(bool snapViewport)
{
    const int pct = selectedScopeTrigPosPercent();
    const double ratio = double(pct) / 100.0;
    if (m_plotArea) {
        for (WaveformWidget *w : m_plotArea->widgets()) {
            if (!w) continue;
            w->setTriggerReferenceRatio(ratio);
            if (snapViewport)
                w->resetHorizontalPositionToReference();
        }
    }
    if (m_quickBar)
        m_quickBar->setTriggerReferencePercent(pct);
    refreshQuickBarHorizontalUi();
    if (!m_recordingMode) updateCaptureTiming();
}

bool MainWindow::activeHardwareCoversScopeView(int &outLen, int &outOff) const
{
    outLen = 0;
    outOff = 0;
    if (!m_running || !m_finiteAcquisition || m_recordingMode || m_sessionArchive || !m_acqController)
        return false;
    const int hwLen = int(m_acqController->activeSampleLenUnits());
    const int hwOff = int(m_acqController->activePostTrgUnits());
    const quint32 hwRate = m_acqController->activeSampleRate();
    if (hwLen <= 0 || hwRate == 0) return false;

    const double selRateHz = selectedSampleRateHz();
    if (selRateHz > 0.0 && quint32(qRound64(selRateHz)) != hwRate)
        return false;

    quint32 visible = 0;
    for (int ch : m_model->enabledChannels())
        visible |= 1u << ch;
    visible &= m_plotArea->combinedChannelMask();
    if (visible != m_acqController->activeUploadMask())
        return false;

    const int maxMu = maximumCaptureUnits(visible);
    const int minDepth = qMin(selectedScopeMemDepthUnits(), maxMu);
    const double unitMs = kPointsPerUnit * 1000.0 / double(hwRate);
    const double hPosMs = (m_plotArea && m_plotArea->activeWidget())
        ? m_plotArea->activeWidget()->desiredHorizontalPositionMs() : 0.0;
    const double spanMs = 10.0 * activeTimeScaleMs();
    const double viewStartMs = hPosMs - 0.5 * spanMs;
    const double viewEndMs = hPosMs + 0.5 * spanMs;
    const double hwStartMs = double(hwOff) * unitMs;
    const double hwEndMs = double(hwOff + hwLen) * unitMs;
    const bool coversView = (hwStartMs <= viewStartMs + 1e-6) && (hwEndMs >= viewEndMs - 1e-6);
    if (!coversView) return false;

    const int needForSpan = captureUnits(spanMs, unitMs, maxMu);
    if (minDepth > 0) {
        if (hwLen == minDepth && needForSpan <= minDepth) {
            outLen = hwLen;
            outOff = hwOff;
            return true;
        }
        return false;
    }
    // 自动存储深度模式下：平移仍在当前已采缓冲内且窗长接近时保持当前配置，避免无意义热重启
    if (hwLen <= needForSpan + 2) {
        outLen = hwLen;
        outOff = hwOff;
        return true;
    }
    return false;
}

void MainWindow::sendChannelConfig(int ch, int rangeCode, bool enable)
{
    Q_UNUSED(ch);
    Q_UNUSED(rangeCode);
    Q_UNUSED(enable);
    if (m_running) statusBar()->showMessage(QStringLiteral("通道配置将在下次启动采集时生效"), 4000);
}

void MainWindow::onScopeChanged(bool all)
{
    m_timeLinkedAreas.remove(currentPlotArea());
    currentParamPanel()->setScopeAll(all);
    if (all) broadcastWidgetState(activePlot());
    refreshScopeSummary();
}

void MainWindow::onWidgetCursorDragged(WaveformWidget *src, int cursorId, double ratioX, double ratioY)
{
    Q_UNUSED(cursorId);
    Q_UNUSED(ratioX);
    Q_UNUSED(ratioY);
    // cursorStateChanged 已统一触发 updateMeasurements()，此处不再重复计算测量表
    if (!isScopeAll()) return;
    PlotArea *area = currentPlotArea();
    if (!area || !src) return;
    area->applyCursorState(src->cursorState(), src);
}

void MainWindow::syncRefreshTimerState()
{
    if (!m_refreshTimer) return;
    const bool needRefresh = m_running && !m_finiteAcquisition &&
                             (!m_stack || m_stack->currentWidget() == m_livePage);
    if (needRefresh) {
        if (!m_refreshTimer->isActive()) m_refreshTimer->start(15);
    } else {
        if (m_refreshTimer->isActive()) m_refreshTimer->stop();
    }
}

void MainWindow::onRefreshTimer()
{
    if (!m_running || m_finiteAcquisition || (m_stack && m_stack->currentWidget() != m_livePage)) {
        syncRefreshTimerState();
        return;
    }
    WaveformModel *model = m_model;
    if (!model) return;

    quint32 refreshed = 0;
    const quint32 enabledMask = model->enabledChannelMask();
    const int nch = qMin(model->numChannels(), 32);
    for (int ch = 0; ch < nch; ++ch) {
        if (!(enabledMask & (1u << ch))) continue;
        ChannelData &cd = model->channelWritable(ch);
        if (!cd.ring || cd.offlineData) continue;
        const quint64 latest = cd.ring->totalWritten();
        if (latest == cd.displayedSequence) continue;
        cd.displayedSequence = latest;
        if (!cd.ring->indexed() && cd.ring->available() == 0) continue;
        refreshed |= 1u << ch;
    }
    if (refreshed) model->notifyDataArrived(refreshed, 0, qMax(m_latestStreamPoint, model->totalPushed()));
}

void MainWindow::appendLog(const QString &msg) { qDebug() << msg; }

void MainWindow::setRecordingMode(bool recording)
{
    if (m_running) {
        if (recording == m_recordingMode) {
            m_stack->setCurrentWidget(m_livePage);
            updateAcquisitionControls();
        } else {
            updateAcquisitionControls();
        }
        return;
    }
    m_recordingMode = recording;
    m_stack->setCurrentWidget(m_livePage);
    for (WaveformWidget *p : m_plotArea->widgets())
        p->setRollActive(!triggeredAcquisition() && !m_recordingMode);
    updateAcquisitionControls();
    updateCaptureTiming();
}

bool MainWindow::triggeredAcquisition() const
{
    if (!m_recordingMode)
        return !m_autoRollEnabled || activeTimeScaleMs() < kRollThresholdMsPerDiv;
    return m_storageAcqIndex == 1;
}

bool MainWindow::archiveEnabled() const
{
    return m_recordingMode ? m_storageArchive : m_scopeArchive;
}

void MainWindow::updateAcquisitionControls()
{
    if (!m_finiteOptionsWidget) return;
    const bool live = m_stack->currentWidget() == m_livePage;
    const bool scope = !m_recordingMode;
    const bool storedReplay = !live && m_replayBrowser && (m_replayBrowser->currentWidget() == m_recordPanel);
    const bool busyLock = m_running || m_remoteStandaloneActive;
    const bool triggered = m_running ? m_finiteAcquisition : triggeredAcquisition();
    const bool archive = m_running ? m_sessionArchive : archiveEnabled();
    const bool canSingle = live && triggered && !busyLock;
    const bool canEditFinite = live && triggered && (!busyLock || (!m_sessionArchive && !m_remoteStandaloneActive));

    m_scopeModeButton->setChecked(live && scope);
    m_recordingModeButton->setChecked(live && !scope);
    if (m_replayModeButton) m_replayModeButton->setChecked(!live);
    m_scopeModeButton->setEnabled((!busyLock) || scope);
    m_recordingModeButton->setEnabled((!busyLock) || !scope);
    if (m_replayModeButton) m_replayModeButton->setEnabled(true);

    if (m_liveSessionPod) m_liveSessionPod->setVisible(live);
    if (m_liveRightPod) m_liveRightPod->setVisible(live);
    if (m_replaySessionPod) m_replaySessionPod->setVisible(!live);
    if (m_sessionStripLay && m_sessionStripLay->count() >= 5) {
        // index 2 = 左侧弹簧, index 4 = 右侧弹簧：实时/回放两种左侧宽度下均保持「叠加|共轴」居中偏左
        m_sessionStripLay->setStretch(2, live ? 2 : 3);
        m_sessionStripLay->setStretch(4, live ? 5 : 6);
    }
    if (m_storageOptionsWidget) m_storageOptionsWidget->setVisible(live && !scope);
    if (m_storageContBtn) m_storageContBtn->setEnabled(!busyLock);
    if (m_storageTrigBtn) m_storageTrigBtn->setEnabled(!busyLock);
    m_finiteOptionsWidget->setVisible(live && triggered);
    if (m_captureTimingLabel) m_captureTimingLabel->setVisible(live && triggered);
    if (m_sampleRateWidget) m_sampleRateWidget->setVisible(live);
    m_sampleRateCombo->setEnabled(live && !busyLock);
    m_sampleRateCombo->setToolTip(busyLock
        ? QStringLiteral("采集中锁定采样率，请先停止采集再修改")
        : QStringLiteral("选择当前采集模式采样率"));

    if (m_memDepthWrap) m_memDepthWrap->setVisible(scope);
    if (m_memDepthCombo) m_memDepthCombo->setEnabled(canEditFinite && scope);
    if (m_trigPosCombo) m_trigPosCombo->setEnabled(canEditFinite && scope);
    if (m_manualTimingWrap) m_manualTimingWrap->setVisible(!scope);
    m_captureDuration->setEnabled(canEditFinite && !scope);
    m_triggerOffset->setEnabled(canEditFinite && !scope);
    m_singleAct->setVisible(live && triggered);
    m_singleAct->setEnabled(canSingle);
    m_autoAct->setVisible(live && scope && !m_remoteStandaloneActive);

    {
        const QSignalBlocker block(m_archiveBtn);
        m_archiveBtn->setChecked(archive);
    }
    m_archiveBtn->setText(archive ? QStringLiteral("● 存盘: 开") : QStringLiteral("● 存盘: 关"));
    m_archiveBtn->setEnabled(live && !busyLock);
    m_archiveBtn->setToolTip(QStringLiteral("开启后将本次采集的原始波形保存到设备"));

    m_runAct->setVisible(live || m_running);
    m_runAct->setEnabled(live || m_running);
    m_runAct->setText((!m_running && m_remoteStandaloneActive)
        ? QStringLiteral("停止脱机录盘")
        : (scope ? (m_running ? QStringLiteral("停止") : QStringLiteral("运行"))
                 : archive ? (m_running ? QStringLiteral("停止记录") : QStringLiteral("开始记录"))
                           : (m_running ? QStringLiteral("停止采集") : QStringLiteral("开始采集"))));
    for (QWidget *w : m_runAct->associatedWidgets()) {
        if (auto *tb = qobject_cast<QToolButton *>(w)) {
            if (tb->property("running").toBool() != busyLock) {
                tb->setProperty("running", busyLock);
                tb->style()->unpolish(tb);
                tb->style()->polish(tb);
                tb->update();
            }
        }
    }

    if (m_channelsDockStack) m_channelsDockStack->setCurrentIndex(live ? 0 : 1);
    if (m_channelsDockTitle) m_channelsDockTitle->setTitle(live ? QStringLiteral("通道管理") : QStringLiteral("回放浏览"));
    if (!live && m_channelsDock && !m_channelsDock->isFloating() && m_channelsDock->width() < 332)
        resizeDocks({m_channelsDock}, {340}, Qt::Horizontal);
    if (m_measureDockStack) m_measureDockStack->setCurrentIndex(live ? 0 : 1);
    if (m_acqDispDockStack) m_acqDispDockStack->setCurrentIndex(live ? 0 : 1);
    if (m_mathDockStack) m_mathDockStack->setCurrentIndex(live ? 0 : 1);
    if (m_fftDockStack && m_fftDockStack->currentIndex() != (live ? 0 : 1)) {
        m_fftDockStack->setCurrentIndex(live ? 0 : 1);
        m_eyePanel->requestRefresh();
        if (!m_fftDock->isHidden() && currentModel()->fftConfig().enabled)
            currentFftPanel()->refreshSpectrum();
    }
    if (m_cursorDockStack) m_cursorDockStack->setCurrentIndex(live ? 0 : 1);
    if (m_protocolDockWidget) {
        m_protocolDockWidget->setLiveMode(live);
        m_protocolDockWidget->setRecordReplayMode(storedReplay);
    }

    const ParameterPanel::Mode activeMode = live
        ? (scope ? ParameterPanel::Mode::Scope : ParameterPanel::Mode::Recording)
        : (storedReplay ? ParameterPanel::Mode::RecordReplay : ParameterPanel::Mode::FileReplay);

    m_paramPanel->setMode(scope ? ParameterPanel::Mode::Scope : ParameterPanel::Mode::Recording,
                          triggered, archive);
    if (m_replayParamPanel) {
        m_replayParamPanel->setMode(storedReplay ? ParameterPanel::Mode::RecordReplay
                                                 : ParameterPanel::Mode::FileReplay);
    }
    if (m_quickBar) {
        m_quickBar->setTriggerReferencePercent(selectedScopeTrigPosPercent());
        m_quickBar->setMode(activeMode, live ? triggered : false, archive);
        m_quickBar->setRunning(busyLock);
        m_quickBar->setSingleArmed(m_running && m_singleCapture);
        m_quickBar->setSingleEnabled(canSingle);
    }
    if (m_replayMeasurePanel)
        m_replayMeasurePanel->setDualSupported(!storedReplay);
    m_channelSidebar->setRunning(busyLock);
    updateBoardControls();
    updateTriggerControls();
    refreshScopeSummary();
    syncRefreshTimerState();
}

void MainWindow::updateTriggerControls()
{
    const bool finite = m_running ? m_finiteAcquisition : triggeredAcquisition();
    const bool active = finite && m_running;
    const bool configLocked = active && m_sessionArchive;
    const bool channelTrigger = finite && m_model->trigMode() != TrigMode::Software;
    const bool supported = m_comm->supportsAutoForce();
    const bool forceCapture = m_comm->supportsForceCapture();
    const bool steadyRepeat = active && m_repeatCapture && !m_stopping;
    QString hint;
    bool forceEnabled = false;
    if (steadyRepeat && forceCapture) {
        const bool pending = m_acqController->isForcePending();
        hint = pending ? QStringLiteral("强制触发已请求，等待波形。")
                       : QStringLiteral("点击强制采一轮。");
        forceEnabled = m_comm->isConnected() && !pending;
    } else if (steadyRepeat && channelTrigger && supported) {
        hint = m_showingTriggerWait ? m_acqController->forceTriggerStatus()
                                    : QStringLiteral("连续触发运行中。");
        forceEnabled = m_comm->isConnected() && m_acqController->canForceTrigger();
    } else {
        if (finite && forceCapture) {
            hint = active ? m_acqController->forceTriggerStatus()
                          : QStringLiteral("点击强制采一轮，完成后停止。");
        } else if (channelTrigger && supported) {
            hint = active ? m_acqController->forceTriggerStatus()
                          : QStringLiteral("当前设备版本仅支持在等待边沿时强制触发。");
        } else if (configLocked) {
            hint = channelTrigger && m_singleCapture
                ? QStringLiteral("单次 · 不自动补采")
                : QStringLiteral("存储记录运行中 · 停止后可调整触发");
        } else if (active && channelTrigger && m_singleCapture) {
            hint = QStringLiteral("单次 · 不自动补采");
        } else if (channelTrigger && m_comm->isConnected()) {
            hint = QStringLiteral("当前设备未报告强制触发能力。");
        }
        forceEnabled = m_comm->isConnected() &&
                       (m_acqController->canForceTrigger() ||
                        (forceCapture && (!active || m_repeatTimer.isActive())));
    }
    const bool trigPolicyAuto = (m_running ? m_sessionRecordingMode : m_recordingMode)
        ? m_storageAutoTrigger : m_scopeAutoTrigger;
    const bool forceAvail = finite && (forceCapture || (channelTrigger && supported));
    m_paramPanel->setTriggerConfiguration(configLocked, hint);
    m_paramPanel->setTriggerPolicy(trigPolicyAuto, supported);
    m_paramPanel->setForceTriggerAvailable(forceAvail, forceEnabled, hint);
    if (m_quickBar) {
        m_quickBar->setTriggerConfiguration(configLocked, hint);
        m_quickBar->setTriggerPolicy(trigPolicyAuto, supported);
        m_quickBar->setForceTriggerAvailable(forceAvail, forceEnabled, hint);
    }
    for (WaveformWidget *plot : m_plotArea->widgets()) {
        plot->setTriggerMarkersVisible(finite);
        plot->setTriggerLevelVisible(channelTrigger);
        plot->setTriggerLevelEditable(channelTrigger && !configLocked);
    }
}

void MainWindow::updateCaptureTiming()
{
    const bool triggered = m_running ? m_finiteAcquisition : triggeredAcquisition();
    if (!m_captureTimingLabel || !triggered || (m_running && m_sessionArchive)) return;
    const double rateHz = selectedSampleRateHz();
    if (rateHz <= 0.0) return;
    const double unitMs = kPointsPerUnit * 1000.0 / rateHz;
    quint32 visible = 0;
    for (int ch : m_model->enabledChannels())
        visible |= 1u << ch;
    visible &= m_plotArea->combinedChannelMask();
    const int maximum = maximumCaptureUnits(visible);
    const double maxMs = maximum * unitMs;

    if (!m_recordingMode) {
        const double hPosMs = (m_plotArea && m_plotArea->activeWidget())
            ? m_plotArea->activeWidget()->desiredHorizontalPositionMs() : 0.0;
        const int fixedDepth = selectedScopeMemDepthUnits();
        const int repeatCap = (!m_running || m_repeatCapture) ? scopeRepeatCapUnits() : 0;
        const int planMax = fixedDepth > 0
            ? qMin(maximum, fixedDepth)
            : (repeatCap > 0 ? qMin(maximum, repeatCap) : maximum);
        int length = 1;
        int offset = 0;
        bool clamped = false;
        const bool usingActive = activeHardwareCoversScopeView(length, offset);
        if (!usingActive) {
            computeScopeCapturePlan(activeTimeScaleMs(), hPosMs, unitMs, planMax,
                                    maximumPretriggerUnits(planMax),
                                    fixedDepth > 0 ? planMax : 0, length, offset, clamped);
        }
        const double durationMs = length * unitMs;
        const QString duration = durationMs < 1000.0
            ? QStringLiteral("%1 ms").arg(durationMs, 0, 'f', 3)
            : QStringLiteral("%1 s").arg(durationMs / 1000.0, 0, 'f', 3);
        const QString ptsText = locale().toString(length * kPointsPerUnit);
        const quint64 frameBytes = quint64(length) * kPointsPerUnit * qMax(1u, qPopulationCount(visible)) * 2ULL;
        const QString sizeTag = frameBytes >= (16ULL << 20)
            ? QStringLiteral(" · %1/帧").arg(formatStorageBytes(frameBytes))
            : QString();
        QString spanText;
        const int trigPct = selectedScopeTrigPosPercent();
        const double refHPos = (0.5 - double(trigPct) / 100.0) * 10.0 * activeTimeScaleMs();
        if ((!usingActive && std::fabs(hPosMs) < 1e-6) ||
            (usingActive && offset < 0 && offset * -2 == length)) {
            spanText = QStringLiteral("T0 居中");
        } else {
            const double startMs = double(offset) * unitMs;
            const double endMs = double(offset + length) * unitMs;
            auto fmtEdge = [](double v) {
                return QStringLiteral("%1%2").arg(v > 1e-9 ? QStringLiteral("+") : QString()).arg(v, 0, 'f', 3);
            };
            if (!usingActive && trigPct != 50 && std::fabs(hPosMs - refHPos) <= qMax(1e-5, 1e-3 * activeTimeScaleMs())) {
                spanText = QStringLiteral("T0 %1% (%2 ~ %3 ms)")
                    .arg(trigPct).arg(fmtEdge(startMs), fmtEdge(endMs));
            } else {
                spanText = QStringLiteral("%1 ~ %2 ms").arg(fmtEdge(startMs), fmtEdge(endMs));
            }
        }
        const QString clampTag = !clamped ? QString()
            : (fixedDepth > 0 && planMax < maximum
                ? QStringLiteral("（固定深度 %1 上限）").arg(m_memDepthCombo ? m_memDepthCombo->currentText() : QString())
                : (repeatCap > 0 && planMax < maximum
                    ? QStringLiteral("（流畅限幅，单次可满深）")
                    : QStringLiteral("（已达满深上限）")));
        m_captureTimingLabel->setText(
            QStringLiteral("采集窗 %1 · %2 点/路%3 · %4%5")
                .arg(duration, ptsText, sizeTag, spanText, clampTag));
        m_captureTimingLabel->setToolTip(QStringLiteral(
            "示波模式根据时基、存储深度与左右偏移自动下发硬件采集窗口\n"
            "当前通道组合满深度上限：%1 s，%2 点/路\n"
            "大时基连续刷新如需更高帧率，可将存储深度切为「流畅自动 (≤2M)」，点「单次」仍抓满深。")
            .arg(maxMs / 1000.0, 0, 'f', 3).arg(locale().toString(maximum * kPointsPerUnit)));
        return;
    }

    const QSignalBlocker durationSignals(m_captureDuration);
    const QSignalBlocker offsetSignals(m_triggerOffset);
    const double cleanMaxDur = qMax(0.001, std::floor(maxMs * 1000.0 + 1e-9) / 1000.0);
    if (!isSpinBeingEdited(m_captureDuration) &&
        std::fabs(m_captureDuration->maximum() - cleanMaxDur) > 1e-6) {
        m_captureDuration->setMaximum(cleanMaxDur);
    }

    const double targetMs = m_captureDuration->value();
    const int length = captureUnits(targetMs, unitMs, maximum);
    const int maxPre = maximumPretriggerUnits(maximum);
    const double rawMinOff = double(qMax(1 - length, -maxPre)) * unitMs;
    const double rawMaxOff = double(length) * unitMs;
    double cleanMinOff = std::ceil(rawMinOff * 1000.0 - 1e-9) / 1000.0;
    if (cleanMinOff > 0.0 || std::fabs(cleanMinOff) < 1e-9) cleanMinOff = 0.0;
    double cleanMaxOff = std::floor(rawMaxOff * 1000.0 + 1e-9) / 1000.0;
    if (cleanMaxOff < 0.0 || std::fabs(cleanMaxOff) < 1e-9) cleanMaxOff = 0.0;
    if (cleanMaxOff < cleanMinOff) cleanMaxOff = cleanMinOff;

    if (!isSpinBeingEdited(m_triggerOffset) &&
        (std::fabs(m_triggerOffset->minimum() - cleanMinOff) > 1e-6 ||
         std::fabs(m_triggerOffset->maximum() - cleanMaxOff) > 1e-6)) {
        m_triggerOffset->setRange(cleanMinOff, cleanMaxOff);
    }

    const double durationMs = length * unitMs;
    const double durStep = niceDecimalStep(qMax(targetMs, unitMs) / 10.0, 0.001, 1000.0);
    if (std::fabs(m_captureDuration->singleStep() - durStep) > 1e-6)
        m_captureDuration->setSingleStep(durStep);
    const double offStep = niceDecimalStep(durationMs / 20.0, 0.001, 1000.0);
    if (std::fabs(m_triggerOffset->singleStep() - offStep) > 1e-6)
        m_triggerOffset->setSingleStep(offStep);

    const int offset = captureOffsetUnits(m_triggerOffset->value(), unitMs, length, maxPre);
    const QString duration = durationMs < 1000.0
        ? QStringLiteral("%1 ms").arg(durationMs, 0, 'f', 3)
        : QStringLiteral("%1 s").arg(durationMs / 1000.0, 0, 'f', 3);
    const QString timing = QStringLiteral("实际 %1 · %2 点/路")
        .arg(duration).arg(locale().toString(length * kPointsPerUnit));
    m_captureTimingLabel->setText(timing + (targetMs > maxMs ? QStringLiteral("（已达上限）") : QString()));
    m_captureTimingLabel->setToolTip(QStringLiteral("当前通道组合上限：%1 秒，%2 点/路")
        .arg(maxMs / 1000.0, 0, 'f', 3).arg(locale().toString(maximum * kPointsPerUnit)));
    QString offTip = QStringLiteral(
        "实际偏移 %1 ms（按每通道 1024 点对齐）。\n"
        "当前可调范围：%2 ~ +%3 ms（步进 %4 ms，Ctrl 微调 / Shift 粗调）。\n"
        "负值包含触发前预触发数据，正值从触发后延时开始。")
        .arg(offset * unitMs, 0, 'f', 3)
        .arg(cleanMinOff, 0, 'f', 3)
        .arg(cleanMaxOff, 0, 'f', 3)
        .arg(offStep, 0, 'f', 3);
    if (cleanMinOff >= -1e-6) {
        offTip += QStringLiteral("\n提示：当前每轮时长仅 1024 点，增大「每轮时长」至 > %1 ms 即可设置负偏移。")
            .arg(unitMs, 0, 'f', 3);
    }
    m_triggerOffset->setToolTip(offTip);
}

bool MainWindow::sharePathMatchesHost(const QString &sharePath, const QString &host) const
{
    const QString norm = QDir::fromNativeSeparators(sharePath.trimmed());
    if (!norm.startsWith(QLatin1String("//"))) return true;
    const QString withoutPrefix = norm.mid(2);
    const int slash = withoutPrefix.indexOf(QLatin1Char('/'));
    const QString shareHost = (slash >= 0 ? withoutPrefix.left(slash) : withoutPrefix).trimmed();
    return shareHost.compare(host.trimmed(), Qt::CaseInsensitive) == 0;
}

void MainWindow::refreshRemoteShares(const QString &hostOverride)
{
    if (isLocalEdition()) return;
    if (m_storageController)
        m_storageController->refreshRemoteShares(hostOverride);
}

void MainWindow::applyConnectionAndShareSettings(const QString &address, quint16 port,
                                                 const QString &sharePath, bool forceConnect)
{
    const QString cleanAddr = address.trimmed();
    QHostAddress parsed;
    if (!parsed.setAddress(cleanAddr) || parsed.protocol() != QAbstractSocket::IPv4Protocol) {
        QMessageBox::warning(this, QStringLiteral("地址无效"), QStringLiteral("请输入有效的 IPv4 地址"));
        return;
    }

    QString cleanShare = QDir::fromNativeSeparators(sharePath.trimmed());
    while (cleanShare.endsWith(QLatin1Char('/')) && cleanShare.size() > 2) cleanShare.chop(1);
    if (!cleanShare.isEmpty() && !sharePathMatchesHost(cleanShare, cleanAddr))
        cleanShare.clear();

    const bool endpointChanged = (m_deviceAddress != cleanAddr || m_devicePort != port);
    const bool shareChanged = (QDir::fromNativeSeparators(m_sharePath) != cleanShare);

    m_deviceAddress = cleanAddr;
    m_devicePort = port;
    m_sharePath = cleanShare;
    m_acqController->setDeviceAddress(cleanAddr);
    m_acqController->setSharePath(cleanShare);

    QSettings settings;
    settings.setValue(QStringLiteral("network/address"), cleanAddr);
    settings.setValue(QStringLiteral("network/port"), port);
    settings.setValue(QStringLiteral("network/share"), cleanShare);

    if (endpointChanged && m_storageController) {
        m_storageController->clearRemoteShares();
        if (m_recordPanel) m_recordPanel->setAvailableShares({});
    }

    updateConnectionUI(m_comm->connectionState());
    if (endpointChanged || shareChanged) {
        if (m_storageController) m_storageController->clearStorageInfo();
        refreshDeviceStorageInfo(false);
    }

    if (forceConnect || endpointChanged || !m_comm->isConnected()) {
        if (m_comm->connectionState() != ScopeDeviceBackend::Disconnected)
            m_comm->disconnectFromDevice();
        m_comm->connectToDevice(parsed, m_devicePort);
    }

    if (endpointChanged || remoteShares().isEmpty() ||
        (m_storageController && m_storageController->shareScanHost() != cleanAddr)) {
        refreshRemoteShares(cleanAddr);
    }

    if (shareChanged && m_stack->currentWidget() == m_replayPage &&
        m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel) {
        openStoredRecordAt(effectiveShareRoot(), 0, false);
    }
}

void MainWindow::pickLocalStorageDirectory()
{
    const QString currentDir = effectiveShareRoot();
    const QString picked = QFileDialog::getExistingDirectory(
        this, QStringLiteral("选择本地波形录盘与回放根目录"), currentDir);
    if (picked.isEmpty()) return;
    m_comm->setLocalStorageRoot(picked);
    m_acqController->setSharePath(m_comm->localStorageRoot());
    updateConnectionUI(m_comm->connectionState());
    if (m_storageController) m_storageController->clearStorageInfo();
    refreshDeviceStorageInfo(true);
    if (m_stack->currentWidget() == m_replayPage &&
        m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel) {
        openStoredRecordAt(effectiveShareRoot(), 0, false);
    }
    statusBar()->showMessage(
        QStringLiteral("本地存储目录已切换为：%1").arg(QDir::toNativeSeparators(m_comm->localStorageRoot())), 4000);
}

void MainWindow::onNetworkSettingsClicked()
{
    if (isLocalEdition()) {
        if (supportsAccessModeSwitch() && m_connSettingsBtn && sender() == m_connSettingsBtn) {
            QMenu menu(this);
            menu.addAction(QStringLiteral("选择本地录盘与回放目录..."), this, &MainWindow::pickLocalStorageDirectory);
            menu.addAction(QStringLiteral("重新扫描本地 PCIe 采集卡"), this, &MainWindow::onConnectBtnClicked);
            menu.addSeparator();
            menu.addAction(QStringLiteral("切换至「远程下位机 (TCP/IP)」模式"), this, [this]() {
                switchDeviceAccessMode(false);
            });
            menu.exec(m_connSettingsBtn->mapToGlobal(QPoint(0, m_connSettingsBtn->height())));
            return;
        }
        pickLocalStorageDirectory();
        return;
    }
    const QString scanHost = m_storageController ? m_storageController->shareScanHost() : QString();
    ConnectionSettingsDialog dlg(m_deviceAddress, m_devicePort, m_sharePath,
                                 m_comm->connectionState(), remoteShares(), scanHost, this);
    if (m_storageController) m_storageController->setActiveConnectionDialog(&dlg);
    connect(&dlg, &ConnectionSettingsDialog::connectRequested, this,
            [this](const QString &address, quint16 port, const QString &sharePath) {
        applyConnectionAndShareSettings(address, port, sharePath, true);
    });
    connect(&dlg, &ConnectionSettingsDialog::scanSharesRequested, this,
            [this](const QString &host) {
        refreshRemoteShares(host);
    });
    if (remoteShares().isEmpty() || scanHost != m_deviceAddress.trimmed())
        refreshRemoteShares(m_deviceAddress);
    if (dlg.exec() == QDialog::Accepted)
        applyConnectionAndShareSettings(dlg.deviceAddress(), dlg.devicePort(), dlg.selectedSharePath(), false);
}

QString MainWindow::effectiveShareRoot() const
{
    if (isLocalEdition()) return m_comm ? m_comm->localStorageRoot() : QString();
    const QString share = m_sharePath.trimmed();
    if (!share.isEmpty()) return share;
    const QString address = m_deviceAddress.trimmed();
    if (address.isEmpty()) return {};
    return QStringLiteral("//%1/WD6522_RECORDS").arg(address);
}

void MainWindow::refreshDeviceStorageInfo(bool userInitiated)
{
    if (m_storageController)
        m_storageController->refreshStorageInfo(userInitiated);
}

void MainWindow::updateStorageUi()
{
    if (m_storageController)
        m_storageController->updateUi();
}

void MainWindow::showDeviceStorageDialog()
{
    if (m_storageController)
        m_storageController->showStorageDialog(this);
}

void MainWindow::updateBoardControls()
{
    const bool live = m_stack && m_stack->currentWidget() == m_livePage;
    const bool connected = m_comm && m_comm->isConnected() && m_hasBoardCaps;
    const bool supportsSwitch = connected &&
        ((m_boardCaps.cap_flags & FRAME_BOARD_CAP_BOARD_SWITCH) != 0u || m_boardCaps.available_boards_mask != 0u);
    const bool supportsPersist = connected &&
        ((m_boardCaps.cap_flags & FRAME_BOARD_CAP_PRESET_PERSIST) != 0u);
    const bool busy = m_running || m_remoteStandaloneActive || m_boardSwitchPending ||
                      m_saveDefaultStep != SaveDefaultStep::Idle;

    if (m_boardSwitchPod) m_boardSwitchPod->setVisible(live && supportsSwitch);
    if (m_board6522Btn && m_board7104Btn) {
        uint16_t avail = m_boardCaps.available_boards_mask;
        if (avail == 0u && connected) {
            avail = (connectedBoardId() == FRAME_BOARD_ID_WD7104)
                ? FRAME_BOARD_MASK_WD7104 : FRAME_BOARD_MASK_WD6522;
        }
        const uint16_t curId = connectedBoardId();
        {
            const QSignalBlocker b1(m_board6522Btn);
            const QSignalBlocker b2(m_board7104Btn);
            m_board6522Btn->setChecked(connected && curId == FRAME_BOARD_ID_WD6522);
            m_board7104Btn->setChecked(connected && curId == FRAME_BOARD_ID_WD7104);
        }
        const bool has6522 = (avail & FRAME_BOARD_MASK_WD6522) != 0u;
        const bool has7104 = (avail & FRAME_BOARD_MASK_WD7104) != 0u;
        m_board6522Btn->setEnabled(supportsSwitch && has6522 && !busy);
        m_board7104Btn->setEnabled(supportsSwitch && has7104 && !busy);
        m_board6522Btn->setToolTip(!has6522
            ? QStringLiteral("当前设备不支持低速 32 路通道模式")
            : busy ? QStringLiteral("正在采集中或切换中，请先停止后再切换采集模式")
                   : QStringLiteral("切换至低速采集模式（32路，最高 1 MHz）"));
        m_board7104Btn->setToolTip(!has7104
            ? QStringLiteral("当前设备不支持高速 4 路通道模式")
            : busy ? QStringLiteral("正在采集中或切换中，请先停止后再切换采集模式")
                   : QStringLiteral("切换至高速采集模式（4路，最高 125 MHz）"));
    }

    if (m_saveDefaultBtn) {
        m_saveDefaultBtn->setVisible(live && supportsPersist);
        m_saveDefaultBtn->setEnabled(supportsPersist && !busy);
        m_saveDefaultBtn->setText(m_saveDefaultStep != SaveDefaultStep::Idle
            ? QStringLiteral("保存中...") : QStringLiteral("保存脱机默认"));
    }

    if (m_standaloneBadge) {
        const bool showBadge = live && connected && m_remoteStandaloneActive;
        if (showBadge) {
            m_standaloneBadge->setText(m_remoteRecordId > 0
                ? QStringLiteral("● 物理开关录盘中 (#%1)").arg(m_remoteRecordId)
                : QStringLiteral("● 物理开关录盘中"));
        }
        m_standaloneBadge->setVisible(showBadge);
    }

    const bool canHostControl = connected && m_hostControlSupported && !m_hostControlInFlight;
    if (m_restartServiceAct) m_restartServiceAct->setEnabled(canHostControl);
    if (m_forceRebootAct) m_forceRebootAct->setEnabled(canHostControl);
    updateTelemetryPollInterval();
    if (m_storageController) m_storageController->updateUi();
}

void MainWindow::updateTelemetryPollInterval()
{
    if (!m_comm || !m_comm->isConnected() || !m_hostTelemetrySupported) {
        m_telemetryPollTimer.stop();
        return;
    }
    const bool dlgOpen = m_storageController && m_storageController->isStorageDialogVisible();
    const bool busyAcq = m_running || m_remoteStandaloneActive;
    const int targetMs = dlgOpen ? 3000 : (busyAcq ? 15000 : 10000);
    if (!m_telemetryPollTimer.isActive() || m_telemetryPollTimer.interval() != targetMs) {
        m_telemetryPollTimer.setInterval(targetMs);
        m_telemetryPollTimer.start();
    }
}

void MainWindow::requestHostControl(uint8_t action, bool skipConfirm)
{
    if (action != FRAME_HOST_CONTROL_RESTART_SERVICE &&
        action != FRAME_HOST_CONTROL_FORCE_REBOOT) {
        return;
    }
    if (!m_comm || !m_comm->isConnected()) {
        showStatusBarWarning(QStringLiteral("未连接下位机，无法执行远程重启"), 4000);
        return;
    }
    if (!m_hostControlSupported) {
        showStatusBarWarning(QStringLiteral("当前下位机服务版本不支持 0x72 远程重启，请更新下位机采集服务"), 5000);
        return;
    }
    if (m_hostControlInFlight) return;

    const bool isReboot = (action == FRAME_HOST_CONTROL_FORCE_REBOOT);
    if (!skipConfirm) {
        const bool activeAcq = m_running || m_remoteStandaloneActive;
        const QString title = isReboot
            ? QStringLiteral("确认强制重启下位机（整机）")
            : QStringLiteral("确认重启下位机采集服务");
        QString detail = isReboot
            ? QStringLiteral("确定要强制重启下位机（%1:%2）操作系统吗？\n\n"
                             "下位机将立即停止采集、保存累计时长并同步磁盘，随后执行系统级强制重启，"
                             "板卡与驱动将完全重新初始化，预计 25~40 秒后自动恢复连接。")
                  .arg(m_deviceAddress).arg(m_devicePort)
            : QStringLiteral("确定要重启下位机（%1:%2）的采集服务吗？\n\n"
                             "下位机将停止当前采集、保存累计时长并重启采集进程，"
                             "预计 3~5 秒后自动恢复连接。")
                  .arg(m_deviceAddress).arg(m_devicePort);
        if (activeAcq) {
            detail.prepend(QStringLiteral("【警告】当前正在进行采集/脱机录盘，执行后将立即中断采集并尝试保存当前已录数据！\n\n"));
        }
        QMessageBox box(QMessageBox::Warning, title, detail, QMessageBox::NoButton, this);
        QPushButton *confirmBtn = box.addButton(
            isReboot ? QStringLiteral("确认强制重启") : QStringLiteral("确认重启服务"),
            QMessageBox::AcceptRole);
        QPushButton *cancelBtn = box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
        box.setDefaultButton(cancelBtn);
        box.setEscapeButton(cancelBtn);
        box.exec();
        if (box.clickedButton() != confirmBtn) return;
    }

    m_hostControlInFlight = true;
    m_hostControlAction = action;
    m_hostControlSeq = m_comm->sendHostControl(action);
    updateBoardControls();
    const QString actLabel = isReboot ? QStringLiteral("强制重启下位机（整机）")
                                      : QStringLiteral("重启下位机采集服务");
    appendLog(QStringLiteral("[系统控制] 已发送「%1」指令至 %2:%3 ...").arg(actLabel, m_deviceAddress).arg(m_devicePort));
    statusBar()->showMessage(QStringLiteral("正在向 %1 发送「%2」指令...").arg(m_deviceAddress, actLabel), 5000);
}

void MainWindow::requestBoardSwitch(uint16_t boardId)
{
    if (!m_comm || !m_comm->isConnected() || !m_hasBoardCaps) {
        updateBoardControls();
        return;
    }
    if (boardId == connectedBoardId()) {
        updateBoardControls();
        return;
    }
    if (m_running || m_remoteStandaloneActive || m_boardSwitchPending ||
        m_saveDefaultStep != SaveDefaultStep::Idle) {
        updateBoardControls();
        showStatusBarWarning(QStringLiteral("请先停止当前采集，再切换采集模式"), 3000);
        return;
    }
    m_boardSwitchPending = true;
    m_hydrateAfterSwitch = true;
    m_boardSwitchSeq = m_comm->sendSelectBoard(boardId);
    updateBoardControls();
    const QString targetName = (boardId == FRAME_BOARD_ID_WD7104)
        ? QStringLiteral("高速 · 4路") : QStringLiteral("低速 · 32路");
    statusBar()->showMessage(QStringLiteral("正在切换采集模式至 %1 ...").arg(targetName), 3000);
}

void MainWindow::cacheBoardLocalUiState(uint16_t boardId)
{
    if (!m_model || !boardId) return;
    QJsonObject obj;
    obj.insert(QStringLiteral("timeScaleMs"), activeTimeScaleMs());
    if (m_memDepthCombo)
        obj.insert(QStringLiteral("scopeMemoryDepthUnits"), m_memDepthCombo->currentData().toInt());
    if (WaveformWidget *w = m_plotArea ? m_plotArea->activeWidget() : nullptr) {
        obj.insert(QStringLiteral("activeChannelMask"), double(w->channelMask()));
        obj.insert(QStringLiteral("focusChannel"), w->focusChannel());
        obj.insert(QStringLiteral("perChannelVertical"), w->perChannelVertical());
    }
    QJsonArray chArr;
    for (int ch = 0; ch < m_model->numChannels(); ++ch) {
        const auto &cd = m_model->channel(ch);
        QJsonObject co;
        co.insert(QStringLiteral("alias"), cd.alias);
        co.insert(QStringLiteral("color"), cd.color.name());
        co.insert(QStringLiteral("probe"), cd.probe);
        co.insert(QStringLiteral("unit"), cd.unit);
        co.insert(QStringLiteral("inverted"), cd.inverted);
        co.insert(QStringLiteral("displayVoltPerDiv"), cd.displayVoltPerDiv);
        co.insert(QStringLiteral("displayOffsetV"), cd.displayOffsetV);
        chArr.append(co);
    }
    obj.insert(QStringLiteral("channels"), chArr);
    m_boardUiCache.insert(boardId, obj);

    QSettings settings;
    const QString key = QStringLiteral("boardState/WD%1").arg(boardId, 4, 16, QLatin1Char('0')).toUpper();
    settings.setValue(key, QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void MainWindow::restoreBoardLocalUiState(uint16_t boardId)
{
    if (!m_model || !boardId) return;
    QJsonObject obj = m_boardUiCache.value(boardId);
    if (obj.isEmpty()) {
        QSettings settings;
        const QString key = QStringLiteral("boardState/WD%1").arg(boardId, 4, 16, QLatin1Char('0')).toUpper();
        const QByteArray raw = settings.value(key).toByteArray();
        if (!raw.isEmpty()) {
            const QJsonDocument doc = QJsonDocument::fromJson(raw);
            if (doc.isObject()) obj = doc.object();
        }
    }
    if (obj.isEmpty()) return;

    const QJsonArray chArr = obj.value(QStringLiteral("channels")).toArray();
    for (int ch = 0; ch < qMin(chArr.size(), m_model->numChannels()); ++ch) {
        const QJsonObject co = chArr.at(ch).toObject();
        if (co.contains(QStringLiteral("alias")))
            m_model->setChannelAlias(ch, co.value(QStringLiteral("alias")).toString());
        if (co.contains(QStringLiteral("color"))) {
            const QColor col(co.value(QStringLiteral("color")).toString());
            if (col.isValid()) m_model->setChannelColor(ch, col);
        }
        if (co.contains(QStringLiteral("probe")) && co.contains(QStringLiteral("unit"))) {
            m_model->setChannelProbe(ch, co.value(QStringLiteral("probe")).toDouble(1.0),
                                     co.value(QStringLiteral("unit")).toString(QStringLiteral("V")));
        }
        if (co.contains(QStringLiteral("inverted")))
            m_model->setChannelInverted(ch, co.value(QStringLiteral("inverted")).toBool(false));
        if (co.contains(QStringLiteral("displayVoltPerDiv")))
            m_model->setChannelDisplayScale(ch, co.value(QStringLiteral("displayVoltPerDiv")).toDouble(1.0));
        if (co.contains(QStringLiteral("displayOffsetV")))
            m_model->setChannelDisplayOffset(ch, co.value(QStringLiteral("displayOffsetV")).toDouble(0.0));
    }
    if (m_plotArea && obj.contains(QStringLiteral("timeScaleMs"))) {
        const double ts = qBound(0.00001, obj.value(QStringLiteral("timeScaleMs")).toDouble(0.05), 100000.0);
        m_plotArea->applyTimeScale(ts);
    }
    if (m_memDepthCombo && obj.contains(QStringLiteral("scopeMemoryDepthUnits"))) {
        const QSignalBlocker blockMem(m_memDepthCombo);
        const int idx = m_memDepthCombo->findData(obj.value(QStringLiteral("scopeMemoryDepthUnits")).toInt(0));
        if (idx >= 0) m_memDepthCombo->setCurrentIndex(idx);
    }
    if (WaveformWidget *w = m_plotArea ? m_plotArea->activeWidget() : nullptr) {
        if (obj.contains(QStringLiteral("perChannelVertical")))
            w->setPerChannelVertical(obj.value(QStringLiteral("perChannelVertical")).toBool(true));
        if (obj.contains(QStringLiteral("activeChannelMask")))
            w->setChannelMask(quint32(obj.value(QStringLiteral("activeChannelMask")).toDouble(1.0)));
        if (obj.contains(QStringLiteral("focusChannel")))
            w->setFocusChannel(obj.value(QStringLiteral("focusChannel")).toInt(0));
    }
}

void MainWindow::applyActiveCfgResponse(const active_cfg_resp_t &cfg)
{
    const bool prevStandalone = m_remoteStandaloneActive;
    const bool prevRemoteRunning = m_remoteRunning;
    const quint64 prevRemoteRecordId = m_remoteRecordId;
    const quint16 prevRemoteDefaultBoard = m_remoteDefaultBoardId;
    m_remoteRunning = (cfg.flags & FRAME_ACTIVE_FLAG_RUNNING) != 0u;
    m_remoteStandaloneActive = (cfg.flags & FRAME_ACTIVE_FLAG_STANDALONE) != 0u;
    m_remoteRecordId = cfg.active_record_id;
    m_remoteDefaultBoardId = cfg.default_board_id;

    const bool shouldHydrate = m_hydrateFromDevicePending && !m_running && m_hasBoardCaps &&
        cfg.board_id == connectedBoardId() &&
        (((cfg.flags & (FRAME_ACTIVE_FLAG_PRESET_SAVED | FRAME_ACTIVE_FLAG_STANDALONE)) != 0u) ||
         m_hydrateAfterSwitch);

    if (m_hydrateFromDevicePending && cfg.board_id == connectedBoardId()) {
        m_hydrateFromDevicePending = false;
        m_hydrateAfterSwitch = false;
    }

    if (shouldHydrate && m_model) {
        const int chLimit = qBound(1, m_deviceAnalogChannels, m_model->numChannels());
        quint32 visibleMask = 0u;
        for (int ch = 0; ch < m_model->numChannels(); ++ch) {
            if (ch >= chLimit) {
                m_model->setChannelEnabled(ch, false);
                m_model->setChannelVisible(ch, false);
                continue;
            }
            const quint32 bit = 1u << ch;
            const bool en = (cfg.channel_mask & bit) != 0u;
            m_model->setChannelEnabled(ch, en);
            m_model->setChannelVisible(ch, en);
            if (en) visibleMask |= bit;

            const CouplingMode cpl = (cfg.gnd_mask & bit)
                ? CouplingMode::GND
                : ((cfg.ac_mask & bit) ? CouplingMode::AC : CouplingMode::DC);
            m_model->setChannelCoupling(ch, cpl);
            m_model->setChannelImp50Ohm(ch, (cfg.imp_50ohm_mask & bit) != 0u);

            const double nomV = VoltageConverter::nominalRangeForCode(cfg.range_code[ch]);
            if (nomV > 0.0) {
                auto &cd = m_model->channelWritable(ch);
                cd.configuredRangeV = nomV;
                cd.rangeVpp = VoltageConverter::effectiveRange(nomV, m_cardRange);
            }
            if (cfg.sample_rate_hz > 0u)
                m_model->channelWritable(ch).sampleRate = double(cfg.sample_rate_hz);
            m_model->channelWritable(ch).cardRange = m_cardRange;
        }
        if (!visibleMask && chLimit > 0) visibleMask = 1u;
        if (m_plotArea) {
            const quint32 validMask = (chLimit >= 32) ? 0xFFFFFFFFu : ((1u << chLimit) - 1u);
            for (WaveformWidget *plot : m_plotArea->widgets()) {
                if (!plot) continue;
                quint32 pm = visibleMask & validMask;
                if (!pm) pm = 1u;
                plot->setChannelMask(pm);
                if (!(pm & (1u << plot->focusChannel())))
                    plot->setFocusChannel(0);
            }
        }
        if (m_sampleRateCombo && cfg.sample_rate_hz > 0u) {
            const QSignalBlocker b(m_sampleRateCombo);
            for (int i = 0; i < m_sampleRateCombo->count(); ++i) {
                if (std::fabs(m_sampleRateCombo->itemData(i, Qt::UserRole).toDouble() -
                              double(cfg.sample_rate_hz)) < 0.5) {
                    m_sampleRateCombo->setCurrentIndex(i);
                    break;
                }
            }
        }

        const bool isPulse = (cfg.trg_edge == FRAME_TRIG_EDGE_NEG_PULSE ||
                              cfg.trg_edge == FRAME_TRIG_EDGE_POS_PULSE);
        const TrigMode tm = isPulse
            ? TrigMode::PulseWidth
            : (cfg.trg_mode ? TrigMode::Channel : TrigMode::Software);
        const int trigSrc = qBound(0, int(cfg.trg_ch), chLimit - 1);
        const TrigEdge edge = (cfg.trg_edge == FRAME_TRIG_EDGE_FALLING ||
                               cfg.trg_edge == FRAME_TRIG_EDGE_NEG_PULSE)
            ? TrigEdge::Falling : TrigEdge::Rising;
        m_scopeAutoTrigger = (cfg.trg_mode == FRAME_TRIGGER_AUTO);
        m_storageAutoTrigger = m_scopeAutoTrigger;
        m_scopeTriggerPolicyChosen = true;

        m_model->setTrigMode(tm);
        m_model->setTrigSource(trigSrc);
        m_model->setTrigEdge(edge);
        const auto &tcd = m_model->channel(trigSrc);
        const double trigSign = tcd.inverted ? -1.0 : 1.0;
        const double userLevel = (double(cfg.trg_level_uv) / 1e6) * qMax(1e-6, tcd.probe) * trigSign;
        m_model->setTrigLevel(userLevel);
        if (m_plotArea) m_plotArea->applyTriggerLevel(userLevel);
        if (cfg.pulse_bot_01us > 0u) {
            m_model->setPulseWidthRangeUs(
                double(cfg.pulse_bot_01us) / 10.0,
                double(qMax(cfg.pulse_bot_01us, cfg.pulse_top_01us)) / 10.0);
        }
        m_model->setTrigHoldoffMs(double(cfg.holdoff_us) / 1000.0);

        m_storageAcqIndex = cfg.acq_mode ? 0 : 1;
        if (m_storageContBtn && m_storageTrigBtn)
            (cfg.acq_mode ? m_storageContBtn : m_storageTrigBtn)->setChecked(true);
        if (cfg.sample_rate_hz > 0u && cfg.sample_len_k > 0u && m_captureDuration && m_triggerOffset) {
            const double unitMs = kPointsPerUnit * 1000.0 / double(cfg.sample_rate_hz);
            const double lenMs = double(cfg.sample_len_k) * unitMs;
            const double offMs = double(cfg.post_trg_k) * unitMs;
            const QSignalBlocker b1(m_captureDuration);
            const QSignalBlocker b2(m_triggerOffset);
            if (!isSpinBeingEdited(m_captureDuration)) {
                if (lenMs > m_captureDuration->maximum()) m_captureDuration->setMaximum(lenMs);
                m_captureDuration->setValue(lenMs);
            }
            if (!isSpinBeingEdited(m_triggerOffset)) {
                if (offMs < m_triggerOffset->minimum()) m_triggerOffset->setMinimum(offMs);
                if (offMs > m_triggerOffset->maximum()) m_triggerOffset->setMaximum(offMs);
                m_triggerOffset->setValue(offMs);
            }
        }

        if (m_channelSidebar) m_channelSidebar->syncFromModel();
        if (m_paramPanel) {
            m_paramPanel->syncTriggerUi(static_cast<int>(m_model->trigMode()), m_model->trigSource(),
                                        static_cast<int>(m_model->trigEdge()), m_model->trigLevel());
            m_paramPanel->syncPulseRangeUi(m_model->pulseMinUs(), m_model->pulseMaxUs());
        }
        refreshFocusVerticalUi();
        refreshQuickBarHorizontalUi();
        refreshQuickBarTriggerUi();
        updateCaptureTiming();
        updateMeasurements();
        if (m_storageController && m_storageController->lastStorageInfo().valid)
            updateStorageUi();
    }

    if (!prevStandalone && m_remoteStandaloneActive) {
        statusBar()->showMessage(QStringLiteral("检测到物理开关 STA_Coll 已触发脱机录盘 (#%1)")
                                     .arg(m_remoteRecordId), 5000);
    } else if (prevStandalone && !m_remoteStandaloneActive) {
        statusBar()->showMessage(QStringLiteral("物理开关 STA_Coll 脱机录盘已停止"), 4000);
        refreshDeviceStorageInfo(false);
    }
    const bool stateChanged = (prevStandalone != m_remoteStandaloneActive) ||
        (prevRemoteRunning != m_remoteRunning) ||
        (prevRemoteRecordId != m_remoteRecordId) ||
        (prevRemoteDefaultBoard != m_remoteDefaultBoardId);
    if (shouldHydrate || stateChanged)
        updateAcquisitionControls();
}

void MainWindow::saveDeviceDefaultPreset()
{
    if (!m_comm || !m_comm->isConnected() || !m_hasBoardCaps) {
        showStatusBarWarning(QStringLiteral("请先连接设备后再保存脱机默认配置"), 3000);
        return;
    }
    if (m_running || m_remoteStandaloneActive || m_boardSwitchPending ||
        m_saveDefaultStep != SaveDefaultStep::Idle) {
        showStatusBarWarning(QStringLiteral("请先停止当前采集后再保存脱机默认"), 3000);
        return;
    }

    uint32_t uploadMask = 0u;
    if (!prepareAcquisitionConfig(triggeredAcquisition(), true, AcquisitionController::DataMode::Smb,
                                  m_saveDefaultCh, m_saveDefaultMod, uploadMask, m_saveDefaultExt, false)) {
        return;
    }

    if (m_saveDefaultExt.useBoardFrontendCmd && m_comm->supportsBoardCaps()) {
        m_saveDefaultStep = SaveDefaultStep::PreClearFrontend;
        m_saveDefaultSeq = m_comm->sendSetChFrontend(ch_frontend_cfg_t{0u, 0u, 0u});
    } else {
        m_saveDefaultStep = SaveDefaultStep::ChannelCfg;
        m_saveDefaultSeq = m_comm->sendSetChCfg(m_saveDefaultCh);
    }
    updateBoardControls();
    statusBar()->showMessage(QStringLiteral("正在将当前模式与采集参数写入设备脱机默认..."), 3000);
}

void MainWindow::advanceSaveDefaultStep()
{
    if (!m_comm || !m_comm->isConnected()) {
        finishSaveDefault(false, QStringLiteral("连接断开，保存脱机默认失败"));
        return;
    }

    auto sendSampleOrAfter = [this]() {
        if (m_saveDefaultExt.useSampleRateHzCmd && m_saveDefaultExt.sampleRateHz > 0u &&
            m_comm->supportsBoardCaps()) {
            m_saveDefaultStep = SaveDefaultStep::SampleRateHz;
            m_saveDefaultSeq = m_comm->sendSetSampleRateHz(m_saveDefaultExt.sampleRateHz);
            return;
        }
        if (m_comm->supportsExtTrigger() && m_saveDefaultMod.acq_mode == 0 &&
            m_saveDefaultMod.trg_mode != FRAME_TRIGGER_SOFTWARE) {
            const trig_ext_cfg_t extCfg{m_saveDefaultExt.pulseBot01Us, m_saveDefaultExt.pulseTop01Us,
                                        m_saveDefaultExt.holdoffUs};
            m_saveDefaultStep = SaveDefaultStep::TrigExtCfg;
            m_saveDefaultSeq = m_comm->sendSetTrigExt(extCfg);
            return;
        }
        m_saveDefaultStep = SaveDefaultStep::ModuleCfg;
        m_saveDefaultSeq = m_comm->sendModuleCfg(m_saveDefaultMod, false);
    };

    switch (m_saveDefaultStep) {
    case SaveDefaultStep::PreClearFrontend:
        m_saveDefaultStep = SaveDefaultStep::ChannelCfg;
        m_saveDefaultSeq = m_comm->sendSetChCfg(m_saveDefaultCh);
        break;
    case SaveDefaultStep::ChannelCfg:
        if (m_saveDefaultExt.useBoardFrontendCmd && m_comm->supportsBoardCaps()) {
            m_saveDefaultStep = SaveDefaultStep::FrontendCfg;
            m_saveDefaultSeq = m_comm->sendSetChFrontend(
                ch_frontend_cfg_t{m_saveDefaultExt.acMask, m_saveDefaultExt.gndMask,
                                  m_saveDefaultExt.imp50OhmMask});
        } else if (m_comm->supportsHardwareCoupling()) {
            m_saveDefaultStep = SaveDefaultStep::CouplingCfg;
            m_saveDefaultSeq = m_comm->sendSetChCoupling(m_saveDefaultExt.acMask);
        } else {
            sendSampleOrAfter();
        }
        break;
    case SaveDefaultStep::FrontendCfg:
    case SaveDefaultStep::CouplingCfg:
        sendSampleOrAfter();
        break;
    case SaveDefaultStep::SampleRateHz:
        if (m_comm->supportsExtTrigger() && m_saveDefaultMod.acq_mode == 0 &&
            m_saveDefaultMod.trg_mode != FRAME_TRIGGER_SOFTWARE) {
            const trig_ext_cfg_t extCfg{m_saveDefaultExt.pulseBot01Us, m_saveDefaultExt.pulseTop01Us,
                                        m_saveDefaultExt.holdoffUs};
            m_saveDefaultStep = SaveDefaultStep::TrigExtCfg;
            m_saveDefaultSeq = m_comm->sendSetTrigExt(extCfg);
        } else {
            m_saveDefaultStep = SaveDefaultStep::ModuleCfg;
            m_saveDefaultSeq = m_comm->sendModuleCfg(m_saveDefaultMod, false);
        }
        break;
    case SaveDefaultStep::TrigExtCfg:
        m_saveDefaultStep = SaveDefaultStep::ModuleCfg;
        m_saveDefaultSeq = m_comm->sendModuleCfg(m_saveDefaultMod, false);
        break;
    case SaveDefaultStep::ModuleCfg:
        m_saveDefaultStep = SaveDefaultStep::SaveDefault;
        m_saveDefaultSeq = m_comm->sendSaveDefaultCfg();
        break;
    case SaveDefaultStep::SaveDefault: {
        const QString modeName = (connectedBoardId() == FRAME_BOARD_ID_WD7104)
            ? QStringLiteral("高速 · 4路") : QStringLiteral("低速 · 32路");
        const QString rateText = m_sampleRateCombo ? m_sampleRateCombo->currentText() : QString();
        const int chCount = qPopulationCount(m_saveDefaultCh.enable_mask);
        finishSaveDefault(true, QStringLiteral("已保存为设备脱机默认：%1 · %2 · %3 通道 · %4")
            .arg(modeName, rateText).arg(chCount)
            .arg(m_saveDefaultMod.acq_mode ? QStringLiteral("连续模式2") : QStringLiteral("触发模式3")));
        if (m_comm && m_comm->isConnected()) m_comm->sendQueryActiveCfg();
        break;
    }
    case SaveDefaultStep::Idle:
        break;
    }
}

void MainWindow::finishSaveDefault(bool ok, const QString &message)
{
    m_saveDefaultStep = SaveDefaultStep::Idle;
    m_saveDefaultSeq = 0;
    updateBoardControls();
    if (!message.isEmpty()) {
        appendLog(message);
        if (ok) statusBar()->showMessage(message, 5000);
        else showStatusBarWarning(message, 5000);
    }
}

namespace {
QString formatElapsedClockMs(quint64 elapsedMs)
{
    const quint64 totalSec = elapsedMs / 1000ULL;
    const quint64 hrs = totalSec / 3600ULL;
    const quint64 mins = (totalSec % 3600ULL) / 60ULL;
    const quint64 secs = totalSec % 60ULL;
    return QStringLiteral("%1:%2:%3")
        .arg(hrs, 2, 10, QLatin1Char('0'))
        .arg(mins, 2, 10, QLatin1Char('0'))
        .arg(secs, 2, 10, QLatin1Char('0'));
}

QString formatCompactPoints(quint64 points)
{
    if (points >= 1000000000ULL)
        return QStringLiteral("%1 Gpts").arg(double(points) / 1e9, 6, 'f', 2);
    if (points >= 1000000ULL)
        return QStringLiteral("%1 Mpts").arg(double(points) / 1e6, 6, 'f', 2);
    if (points >= 1000ULL)
        return QStringLiteral("%1 Kpts").arg(double(points) / 1e3, 6, 'f', 2);
    return QStringLiteral("%1  pts").arg(points, 6);
}

QString formatFixedStorageBytes(quint64 bytes)
{
    static const char *kUnits[] = {"B ", "KB", "MB", "GB", "TB"};
    double val = double(bytes);
    int u = 0;
    while (val >= 1024.0 && u < 4) {
        val /= 1024.0;
        ++u;
    }
    return QStringLiteral("%1 %2").arg(val, 6, 'f', u == 0 ? 0 : 2).arg(QLatin1String(kUnits[u]));
}
} // namespace

void MainWindow::setupLiveRecordingBanner(QVBoxLayout *liveLayout)
{
    if (!liveLayout) return;
    m_liveRecBanner = new QFrame(m_liveCaptureBox);
    m_liveRecBanner->setObjectName(QStringLiteral("liveRecordingBanner"));
    m_liveRecBanner->setFixedHeight(38);
    m_liveRecBanner->setStyleSheet(QStringLiteral(
        "QFrame#liveRecordingBanner { background: qlineargradient(x1:0,y1:0,x2:1,y2:0,"
        " stop:0 #0B1928, stop:0.5 #0E2235, stop:1 #0B1928);"
        " border: 1px solid #1E4D6B; border-radius: 4px; }"));

    auto *lay = new QHBoxLayout(m_liveRecBanner);
    lay->setContentsMargins(10, 3, 8, 3);
    lay->setSpacing(10);

    m_liveRecStateLbl = new QLabel(QStringLiteral("● 正在录盘"), m_liveRecBanner);
    m_liveRecStateLbl->setObjectName(QStringLiteral("liveRecordingState"));
    m_liveRecStateLbl->setAlignment(Qt::AlignCenter);
    m_liveRecStateLbl->setMinimumWidth(132);
    m_liveRecStateLbl->setStyleSheet(QStringLiteral(
        "color:#FFE7EC; background:#5A1927; border:1px solid #E2546A;"
        " border-radius:3px; padding:2px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace;"
        " font-size:12px; font-weight:bold;"));
    lay->addWidget(m_liveRecStateLbl);

    m_liveRecRateLbl = new QLabel(QStringLiteral("   --.- MB/s"), m_liveRecBanner);
    m_liveRecRateLbl->setObjectName(QStringLiteral("liveRecordingRate"));
    m_liveRecRateLbl->setAlignment(Qt::AlignCenter);
    m_liveRecRateLbl->setMinimumWidth(138);
    m_liveRecRateLbl->setStyleSheet(QStringLiteral(
        "color:#22F2C8; background:#071A24; border:1px solid #1F7085;"
        " border-radius:4px; padding:1px 10px; font-family:\"Consolas\", monospace;"
        " font-size:17px; font-weight:bold;"));
    lay->addWidget(m_liveRecRateLbl);

    m_liveRecDetailLbl = new QLabel(m_liveRecBanner);
    m_liveRecDetailLbl->setObjectName(QStringLiteral("liveRecordingDetail"));
    m_liveRecDetailLbl->setStyleSheet(QStringLiteral(
        "color:#D4E6F6; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace; font-size:12px;"));
    lay->addWidget(m_liveRecDetailLbl, 1);

    m_liveRecFifoLbl = new QLabel(m_liveRecBanner);
    m_liveRecFifoLbl->setObjectName(QStringLiteral("liveRecordingFifo"));
    m_liveRecFifoLbl->setAlignment(Qt::AlignCenter);
    m_liveRecFifoLbl->setMinimumWidth(124);
    m_liveRecFifoLbl->setStyleSheet(QStringLiteral(
        "color:#7CF2BA; background:#0F2A22; border:1px solid #246853;"
        " border-radius:3px; padding:2px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace;"
        " font-size:11px; font-weight:bold;"));
    lay->addWidget(m_liveRecFifoLbl);

    m_liveRecTagLbl = new QLabel(m_liveRecBanner);
    m_liveRecTagLbl->setObjectName(QStringLiteral("liveRecordingTags"));
    m_liveRecTagLbl->setStyleSheet(QStringLiteral(
        "color:#8ED6F5; background:#10253A; border:1px solid #244D70;"
        " border-radius:3px; padding:2px 7px; font-size:11px;"));
    m_liveRecTagLbl->hide();
    lay->addWidget(m_liveRecTagLbl);

    m_liveRecDismissBtn = new QPushButton(QStringLiteral("×"), m_liveRecBanner);
    m_liveRecDismissBtn->setObjectName(QStringLiteral("liveRecordingDismiss"));
    m_liveRecDismissBtn->setFixedSize(22, 22);
    m_liveRecDismissBtn->setCursor(Qt::PointingHandCursor);
    m_liveRecDismissBtn->setToolTip(QStringLiteral("关闭录盘告警条"));
    m_liveRecDismissBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#3C1A22; color:#FECACA; border:1px solid #B91C1C;"
        " border-radius:3px; font-size:13px; font-weight:bold; padding:0; }"
        "QPushButton:hover { background:#631F2C; color:#FFFFFF; }"));
    connect(m_liveRecDismissBtn, &QPushButton::clicked, m_liveRecBanner, &QWidget::hide);
    m_liveRecDismissBtn->hide();
    lay->addWidget(m_liveRecDismissBtn);

    m_liveRecBanner->hide();
    liveLayout->addWidget(m_liveRecBanner, 0);
}

void MainWindow::resetLiveRecordingBanner(bool showInitial, double nominalMBps,
                                          quint64 roundPointsPerCh, int chCount)
{
    m_recNominalMBps = qMax(0.0, nominalMBps);
    m_recRoundPointsPerCh = roundPointsPerCh;
    m_recActiveChCount = qMax(1, chCount);
    m_recTriggerRounds = 0;
    m_recEdgeRounds = 0;
    m_recAutoRounds = 0;
    m_recForceRounds = 0;
    m_recLastTriggerEvent = 0;
    m_recStatsArrived = false;
    m_recStartClock.restart();
    if (!m_liveRecBanner) return;
    m_liveRecDismissBtn->hide();
    if (m_liveRecBannerStyleMode != 0) {
        m_liveRecBannerStyleMode = 0;
        m_liveRecBanner->setStyleSheet(QStringLiteral(
            "QFrame#liveRecordingBanner { background: qlineargradient(x1:0,y1:0,x2:1,y2:0,"
            " stop:0 #0B1928, stop:0.5 #0E2235, stop:1 #0B1928);"
            " border: 1px solid #1E4D6B; border-radius: 4px; }"));
        m_liveRecStateLbl->setStyleSheet(QStringLiteral(
            "color:#FFE7EC; background:#5A1927; border:1px solid #E2546A;"
            " border-radius:3px; padding:2px 8px; font-size:12px; font-weight:bold;"));
    }
    if (m_liveRecRateStyleMode != 0) {
        m_liveRecRateStyleMode = 0;
        m_liveRecRateLbl->setStyleSheet(QStringLiteral(
            "color:#7DD3FC; background:#071A24; border:1px solid #1F7085;"
            " border-radius:4px; padding:1px 10px; font-family:\"Consolas\", monospace;"
            " font-size:17px; font-weight:bold;"));
    }
    if (m_liveRecFifoStyleMode != 0) {
        m_liveRecFifoStyleMode = 0;
        m_liveRecFifoLbl->setStyleSheet(QStringLiteral(
            "color:#7CF2BA; background:#0F2A22; border:1px solid #246853;"
            " border-radius:3px; padding:2px 8px; font-family:\"Consolas\", monospace;"
            " font-size:11px; font-weight:bold;"));
    }
    m_liveRecTagLbl->hide();
    if (showInitial) {
        refreshLiveRecordingBannerTick();
        m_liveRecBanner->show();
        m_liveRecTickTimer.start();
    } else {
        m_liveRecBanner->hide();
        m_liveRecTickTimer.stop();
    }
}

void MainWindow::updateLiveRecordingBannerForTriggerRound(quint64 recordId, quint32 round)
{
    if (recordId != 0) m_lastRecStatsId = recordId;
    m_recTriggerRounds = round;
    if (m_recLastTriggerEvent == FRAME_TRIGGER_EVENT_EDGE) ++m_recEdgeRounds;
    else if (m_recLastTriggerEvent == FRAME_TRIGGER_EVENT_AUTO) ++m_recAutoRounds;
    else if (m_recLastTriggerEvent == FRAME_TRIGGER_EVENT_FORCED) ++m_recForceRounds;
    refreshLiveRecordingBannerTick();
}

void MainWindow::refreshLiveRecordingBannerTick()
{
    if (!m_liveRecBanner || !m_running || !m_sessionArchive) return;
    if (!m_finiteAcquisition && m_recStatsArrived) return; // 连续录盘由实测 record_stats_t 驱动

    const quint64 elapsedMs = m_recStartClock.isValid() ? quint64(m_recStartClock.elapsed()) : 0ULL;
    const QString elapsedText = formatElapsedClockMs(elapsedMs);
    const QString idTag = m_lastRecStatsId ? QStringLiteral(" #%1").arg(m_lastRecStatsId) : QString();

    if (!m_finiteAcquisition) {
        m_liveRecStateLbl->setText(QStringLiteral("● 连续录盘%1").arg(idTag));
        m_liveRecRateLbl->setText(m_recNominalMBps > 0.0
            ? QStringLiteral("%1 MB/s").arg(m_recNominalMBps, 6, 'f', 1)
            : QStringLiteral("  启动中... "));
        m_liveRecDetailLbl->setText(QStringLiteral("已写    --    |  时长 %1  |  %2 路存盘预热中")
            .arg(elapsedText).arg(m_recActiveChCount));
        m_liveRecFifoLbl->setText(QStringLiteral("硬件缓存  --.-%"));
        return;
    }

    // 定长触发录盘（单次触发 / 多轮触发运行）
    m_liveRecStateLbl->setText(m_singleCapture
        ? QStringLiteral("● 单次触发录盘%1").arg(idTag)
        : QStringLiteral("● 触发运行录盘%1").arg(idTag));
    const quint64 bytesPerRound = m_recRoundPointsPerCh * quint64(m_recActiveChCount) * 2ULL;
    const quint64 totalBytes = bytesPerRound * quint64(m_recTriggerRounds);
    const double elapsedSec = qMax(0.1, double(elapsedMs) / 1000.0);
    const double avgMBps = double(totalBytes) / (1000.0 * 1000.0) / elapsedSec;

    if (m_recTriggerRounds > 0) {
        if (m_liveRecRateStyleMode != 1) {
            m_liveRecRateStyleMode = 1;
            m_liveRecRateLbl->setStyleSheet(QStringLiteral(
                "color:#22F2C8; background:#071A24; border:1px solid #1F7085;"
                " border-radius:4px; padding:1px 10px; font-family:\"Consolas\", monospace;"
                " font-size:17px; font-weight:bold;"));
        }
        m_liveRecRateLbl->setText(QStringLiteral("已存 %1 次 · %2 MB/s")
            .arg(m_recTriggerRounds).arg(avgMBps, 0, 'f', 1));
    } else {
        m_liveRecRateLbl->setText(QStringLiteral("等待触发..."));
    }

    QStringList parts;
    if (m_recTriggerRounds > 0) {
        QStringList ev;
        if (m_recEdgeRounds > 0) ev << QStringLiteral("边沿 %1").arg(m_recEdgeRounds);
        if (m_recAutoRounds > 0) ev << QStringLiteral("自动 %1").arg(m_recAutoRounds);
        if (m_recForceRounds > 0) ev << QStringLiteral("强制 %1").arg(m_recForceRounds);
        if (!ev.isEmpty()) parts << ev.join(QStringLiteral(" / "));
        if (totalBytes > 0) parts << QStringLiteral("累计 %1").arg(formatStorageBytes(totalBytes));
    }
    parts << QStringLiteral("时长 %1").arg(elapsedText);
    if (m_recRoundPointsPerCh > 0) {
        parts << QStringLiteral("单轮 %1 × %2路 (%3)")
            .arg(formatCompactPoints(m_recRoundPointsPerCh).trimmed())
            .arg(m_recActiveChCount)
            .arg(formatStorageBytes(bytesPerRound));
    }
    m_liveRecDetailLbl->setText(parts.join(QStringLiteral("  |  ")));
    m_liveRecFifoLbl->setText(QStringLiteral("采样带宽 %1 MB/s").arg(m_recNominalMBps, 0, 'f', 1));
}

void MainWindow::hideLiveRecordingBanner(bool keepOverflowSummary)
{
    m_liveRecTickTimer.stop();
    if (!m_liveRecBanner) return;
    if (keepOverflowSummary) {
        m_liveRecStateLbl->setText(QStringLiteral("⚠ 录盘 #%1 已结束（有溢出）").arg(m_lastRecStatsId));
        m_liveRecDismissBtn->show();
        m_liveRecBanner->show();
    } else {
        m_liveRecDismissBtn->hide();
        m_liveRecBanner->hide();
    }
}

void MainWindow::syncReplayTimelineForFileMode()
{
    if (!m_replayTimelineBar) return;
    if (!m_replayBrowser || m_replayBrowser->currentWidget() != m_fileReplayPane) return;
    auto *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr;
    if (!plot || plot->replayRecord()) {
        m_replayTimelineBar->clear();
        return;
    }
    const double dur = plot->timelineDurationMs();
    if (dur <= 0.0) {
        m_replayTimelineBar->clear();
        return;
    }
    const double win = plot->timeScaleMs() * 10.0;
    const double dataEnd = plot->dataRightEdgeMs();
    const double dataStart = dataEnd - dur;
    const double visEnd = plot->visibleEndMs();
    const double visStart = visEnd - win;

    ReplayTimelineBar::TimelineState st;
    st.active = true;
    st.durationMs = dur;
    st.windowMs = win;
    st.viewStartFromStartMs = qBound(0.0, visStart - dataStart, qMax(0.0, dur - win));
    st.hasTrigger = m_replayFileTriggerValid;
    st.triggerFromStartMs = m_replayFileTriggerValid ? qBound(0.0, -dataStart, dur) : 0.0;
    st.absoluteTime = false;
    st.baseUtcEpochNs = -1;
    m_replayTimelineBar->setRoundNavState({});
    m_replayTimelineBar->setTimelineState(st);
}

void MainWindow::handleRecordStats(const record_stats_t &st)
{
    if (!m_running || !m_sessionArchive) return;
    if (st.record_id != 0) m_lastRecStatsId = st.record_id;
    m_recStatsArrived = true;

    const QString elapsedText = formatElapsedClockMs(st.elapsed_ms);
    const double mbps = double(st.write_kbps) / 1000.0;
    const double fifoPct = double(st.fifo_hwm_permille) / 10.0;
    const QString bytesText = formatStorageBytes(st.written_bytes);
    const bool overflow = (st.fifo_overflows > 0u) || ((st.flags & FRAME_REC_STAT_FLAG_FIFO_OVERFLOW) != 0u);
    const bool highFifo = (st.flags & FRAME_REC_STAT_FLAG_FIFO_HIGH) != 0u;
    const bool directIo = (st.flags & FRAME_REC_STAT_FLAG_DIRECT_IO) != 0u;
    const bool ovwActive = (st.flags & FRAME_REC_STAT_FLAG_OVW_ACTIVE) != 0u;

    if (m_liveRecBanner) {
        if (!m_liveRecBanner->isVisible()) m_liveRecBanner->show();
        m_liveRecDismissBtn->hide();
        if (overflow) {
            if (m_liveRecBannerStyleMode != 1) {
                m_liveRecBannerStyleMode = 1;
                m_liveRecBanner->setStyleSheet(QStringLiteral(
                    "QFrame#liveRecordingBanner { background:#351018; border:1px solid #E11D48; border-radius:4px; }"));
                m_liveRecStateLbl->setStyleSheet(QStringLiteral(
                    "color:#FFFFFF; background:#B91C1C; border:1px solid #FCA5A5;"
                    " border-radius:3px; padding:2px 8px; font-size:12px; font-weight:bold;"));
            }
            m_liveRecStateLbl->setText(QStringLiteral("⚠ 录盘溢出 #%1").arg(st.record_id));
            if (m_liveRecRateStyleMode != 2) {
                m_liveRecRateStyleMode = 2;
                m_liveRecRateLbl->setStyleSheet(QStringLiteral(
                    "color:#FCA5A5; background:#4A121C; border:1px solid #EF4444;"
                    " border-radius:4px; padding:1px 10px; font-family:\"Consolas\", monospace;"
                    " font-size:17px; font-weight:bold;"));
            }
            m_liveRecFifoLbl->setText(QStringLiteral("硬件缓存溢出 ×%1 (%2%)")
                .arg(qMax<quint32>(1u, st.fifo_overflows)).arg(fifoPct, 0, 'f', 1));
            if (m_liveRecFifoStyleMode != 2) {
                m_liveRecFifoStyleMode = 2;
                m_liveRecFifoLbl->setStyleSheet(QStringLiteral(
                    "color:#FFFFFF; background:#991B1B; border:1px solid #F87171;"
                    " border-radius:3px; padding:2px 8px; font-family:\"Consolas\", monospace;"
                    " font-size:11px; font-weight:bold;"));
            }
        } else {
            if (m_liveRecBannerStyleMode != 0) {
                m_liveRecBannerStyleMode = 0;
                m_liveRecBanner->setStyleSheet(QStringLiteral(
                    "QFrame#liveRecordingBanner { background: qlineargradient(x1:0,y1:0,x2:1,y2:0,"
                    " stop:0 #0B1928, stop:0.5 #0E2235, stop:1 #0B1928);"
                    " border: 1px solid #1E4D6B; border-radius: 4px; }"));
                m_liveRecStateLbl->setStyleSheet(QStringLiteral(
                    "color:#FFE7EC; background:#5A1927; border:1px solid #E2546A;"
                    " border-radius:3px; padding:2px 8px; font-size:12px; font-weight:bold;"));
            }
            m_liveRecStateLbl->setText(QStringLiteral("● 正在录盘 #%1").arg(st.record_id));
            if (m_liveRecRateStyleMode != 1) {
                m_liveRecRateStyleMode = 1;
                m_liveRecRateLbl->setStyleSheet(QStringLiteral(
                    "color:#22F2C8; background:#071A24; border:1px solid #1F7085;"
                    " border-radius:4px; padding:1px 10px; font-family:\"Consolas\", monospace;"
                    " font-size:17px; font-weight:bold;"));
            }
            m_liveRecFifoLbl->setText(QStringLiteral("硬件缓存 %1%%2")
                .arg(fifoPct, 4, 'f', 1)
                .arg(highFifo ? QStringLiteral(" 高") : QString()));
            const int fifoMode = (highFifo || fifoPct >= 50.0) ? 1 : 0;
            if (m_liveRecFifoStyleMode != fifoMode) {
                m_liveRecFifoStyleMode = fifoMode;
                if (fifoMode == 1) {
                    m_liveRecFifoLbl->setStyleSheet(QStringLiteral(
                        "color:#FDE68A; background:#3A280B; border:1px solid #D97706;"
                        " border-radius:3px; padding:2px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace;"
                        " font-size:11px; font-weight:bold;"));
                } else {
                    m_liveRecFifoLbl->setStyleSheet(QStringLiteral(
                        "color:#7CF2BA; background:#0F2A22; border:1px solid #246853;"
                        " border-radius:3px; padding:2px 8px; font-family:\"Consolas\", \"Microsoft YaHei UI\", monospace;"
                        " font-size:11px; font-weight:bold;"));
                }
            }
        }
        const QString fixedBytes = formatFixedStorageBytes(st.written_bytes);
        const QString fixedPts = formatCompactPoints(st.written_points);
        m_liveRecRateLbl->setText(QStringLiteral("%1 MB/s").arg(mbps, 6, 'f', 1));
        m_liveRecDetailLbl->setText(QStringLiteral("已写 %1  |  时长 %2  |  每路 %3")
            .arg(fixedBytes, elapsedText, fixedPts));
        QStringList tags;
        if (directIo) tags << QStringLiteral("直写");
        if (ovwActive) tags << QStringLiteral("实时索引");
        if (st.ring_stalls > 0u) tags << QStringLiteral("背压×%1").arg(st.ring_stalls);
        if (!tags.isEmpty()) {
            m_liveRecTagLbl->setText(tags.join(QStringLiteral(" · ")));
            m_liveRecTagLbl->show();
        } else {
            m_liveRecTagLbl->hide();
        }
    }

    QString msg;
    if (overflow) {
        const quint32 count = qMax<quint32>(1u, st.fifo_overflows);
        const bool postCacheDrop =
            (st.written_bytes >= 32ULL * 1000ULL * 1000ULL * 1000ULL) &&
            (m_recNominalMBps > 0.0) && (mbps < m_recNominalMBps * 0.65);
        const QString advice = postCacheDrop
            ? QStringLiteral("（硬盘持续写入缓外掉速，建议停录等待回收或更换 TLC 固态硬盘）")
            : QStringLiteral("（当前带宽超出硬盘持续写入能力，建议降采样率或减少通道）");
        if (m_liveRecFifoLbl) {
            m_liveRecFifoLbl->setToolTip(postCacheDrop
                ? QStringLiteral("已连续写入 %1 后写速降至 %2 MB/s（低于标称 %3 MB/s），属于固态硬盘缓存写满后的缓外掉速")
                      .arg(bytesText).arg(mbps, 0, 'f', 1).arg(m_recNominalMBps, 0, 'f', 1)
                : QStringLiteral("硬件缓存发生溢出，请降低采样率或减少通道数"));
        }
        msg = QStringLiteral("⚠ 录盘丢点 #%1 · %2 MB/s · %3 · %4 · 缓存溢出 %5 次%6")
            .arg(st.record_id)
            .arg(mbps, 0, 'f', 1)
            .arg(elapsedText, bytesText)
            .arg(count)
            .arg(advice);
        if (m_paramPanel) m_paramPanel->setRecordingStatus(msg, true);
        showStatusBarWarning(msg, 6000);
        if (count > m_lastRecOverflowCount) {
            appendLog(msg);
        }
        m_lastRecOverflowCount = count;
    } else {
        const QString compactPts = formatCompactPoints(st.written_points).trimmed();
        const QString panelMsg = QStringLiteral("录盘 #%1  |  %2  |  %3 MB/s\n已写 %4  ·  每路 %5  ·  缓存 %6%%7")
            .arg(st.record_id)
            .arg(elapsedText)
            .arg(mbps, 5, 'f', 1)
            .arg(bytesText, compactPts)
            .arg(fifoPct, 4, 'f', 1)
            .arg(highFifo ? QStringLiteral(" 高") : QString());
        msg = QStringLiteral("录盘 #%1  |  %2  |  %3 MB/s  |  已写 %4  |  每路 %5  |  缓存 %6%%7")
            .arg(st.record_id)
            .arg(elapsedText)
            .arg(mbps, 5, 'f', 1)
            .arg(bytesText, compactPts)
            .arg(fifoPct, 4, 'f', 1)
            .arg(highFifo ? QStringLiteral(" 高") : QString());
        if (m_paramPanel && m_recordingMode) m_paramPanel->setRecordingStatus(panelMsg, false);
        if (!m_statusWarningTimer.isValid() || m_statusWarningTimer.elapsed() >= m_statusWarningHoldMs) {
            statusBar()->showMessage(msg, 2500);
        }
    }
}

ContinuityCheckDialog *MainWindow::continuityCheckDialog() const
{
    return m_continuityDialog;
}

ContinuityCheckContext MainWindow::buildContinuityCheckContext() const
{
    ContinuityCheckContext ctx;

    const bool inSmbReplay = (m_stack && m_stack->currentWidget() == m_replayPage &&
                              m_replayBrowser && m_replayBrowser->currentWidget() == m_recordPanel);
    if (inSmbReplay && m_recordPanel) {
        const auto rec = m_recordPanel->activeReplayRecord();
        if (rec) {
            ctx.isSmbRecord = true;
            ctx.smbRecord = rec;
            WaveformWidget *plot = m_replayPlotArea ? m_replayPlotArea->activeWidget() : nullptr;
            if (plot) {
                const auto viewRange = plot->recordPointRange(WaveformWidget::MeasureRange::View);
                ctx.smbViewFirstPoint = viewRange.first;
                ctx.smbViewEndPoint = viewRange.end;
                ctx.smbVisibleMask = plot->channelMask() & rec->info.channelMask;
            } else {
                ctx.smbVisibleMask = rec->info.channelMask;
            }
            ctx.smbProbeFactors.resize(WD6522_CHANNEL_COUNT);
            ctx.smbInvertedFlags.resize(WD6522_CHANNEL_COUNT);
            ctx.smbChannelNames.resize(WD6522_CHANNEL_COUNT);
            ctx.smbUnits.resize(WD6522_CHANNEL_COUNT);
            for (int ch = 0; ch < int(WD6522_CHANNEL_COUNT); ++ch) {
                if (m_replayModel && ch < m_replayModel->numChannels()) {
                    const auto &cd = m_replayModel->channelInfo(ch);
                    ctx.smbProbeFactors[ch] = cd.probe > 0.0 ? cd.probe : 1.0;
                    ctx.smbInvertedFlags[ch] = cd.inverted;
                    ctx.smbChannelNames[ch] = !cd.alias.isEmpty()
                        ? cd.alias
                        : (!rec->info.channelNames[size_t(ch)].isEmpty()
                               ? rec->info.channelNames[size_t(ch)]
                               : QStringLiteral("CH%1").arg(ch));
                    ctx.smbUnits[ch] = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
                } else {
                    ctx.smbProbeFactors[ch] = 1.0;
                    ctx.smbInvertedFlags[ch] = false;
                    ctx.smbChannelNames[ch] = !rec->info.channelNames[size_t(ch)].isEmpty()
                        ? rec->info.channelNames[size_t(ch)]
                        : QStringLiteral("CH%1").arg(ch);
                    ctx.smbUnits[ch] = QStringLiteral("V");
                }
            }
            return ctx;
        }
    }

    WaveformModel *model = currentModel();
    WaveformWidget *plot = activePlot();
    const bool isFileReplay = (model == m_replayModel);
    ctx.isSmbRecord = false;
    ctx.sourceTitle = isFileReplay ? QStringLiteral("离线回放波形") : QStringLiteral("实时采集波形");
    if (!model) return ctx;

    QList<int> chs = displayedChannelsForPlot(model, plot);
    if (chs.isEmpty()) chs = model->enabledChannels();

    const auto &completed = model->completedCapture();
    const bool hasCompleted = completed.received && completed.points > 0 && completed.sampleRate > 0.0;

    for (int ch : chs) {
        if (ch < 0 || ch >= model->numChannels()) continue;
        const auto &cd = model->channel(ch);
        QVector<qint16> raw;
        double rate = 0.0;
        quint64 baseIdx = 0;
        double timeBaseOffsetMs = 0.0;

        if (hasCompleted && (completed.mask & (1u << ch)) && !cd.samples.isEmpty()) {
            const int n = qMin(cd.samples.size(), completed.points);
            raw = (n == cd.samples.size()) ? cd.samples : cd.samples.mid(0, n);
            rate = completed.sampleRate;
            baseIdx = 0;
            timeBaseOffsetMs = -completed.triggerPointExact * 1000.0 / rate;
        } else if (!cd.offlineData && cd.ring && cd.ring->available() > 0 && cd.sampleRate > 0.0) {
            rate = cd.sampleRate;
            if (cd.ring->indexed()) {
                const auto spans = cd.ring->pointSpans(cd.ring->firstPoint(), cd.ring->endPoint());
                if (!spans.isEmpty()) {
                    const auto &sp = spans.last();
                    const quint32 cnt = quint32(qMin<quint64>(sp.end - sp.first, quint64(cd.ring->capacity())));
                    if (cnt > 0) {
                        raw.resize(int(cnt));
                        const quint32 got = cd.ring->readPoints(raw.data(), sp);
                        raw.resize(int(got));
                        baseIdx = sp.first;
                        timeBaseOffsetMs = double(sp.first) * 1000.0 / rate;
                    }
                }
            } else {
                const quint32 n = cd.ring->available();
                if (n > 0) {
                    raw.resize(int(n));
                    const quint32 got = cd.ring->readWindowBack(raw.data(), n, 0);
                    raw.resize(int(got));
                    baseIdx = 0;
                    timeBaseOffsetMs = model->captureEndMs() - double(got) * 1000.0 / rate;
                }
            }
        } else if (!cd.samples.isEmpty() && cd.sampleRate > 0.0) {
            raw = cd.samples;
            rate = cd.sampleRate;
            baseIdx = 0;
            timeBaseOffsetMs = model->captureEndMs() - double(raw.size()) * 1000.0 / rate;
        }

        if (raw.isEmpty() || rate <= 0.0) continue;
        if (ctx.sampleRateHz <= 0.0) ctx.sampleRateHz = rate;

        ContinuityCheckContext::MemoryChannel mc;
        mc.channel = ch;
        mc.name = !cd.alias.isEmpty() ? cd.alias : QStringLiteral("CH%1").arg(ch);
        mc.unit = cd.unit.isEmpty() ? QStringLiteral("V") : cd.unit;
        const double probe = cd.probe > 0.0 ? cd.probe : 1.0;
        mc.rangeV = cd.rangeVpp * probe;
        mc.baseSampleIndex = baseIdx;
        mc.timeBaseOffsetMs = timeBaseOffsetMs;
        // 仅传递 O(1) 隐式共享 rawSamples 与调理参数，把全量转换与连续性扫描彻底移到后台计算池
        mc.rawSamples = std::move(raw);
        if (hasCompleted && (completed.mask & (1u << ch))) {
            mc.condParams = cd.conditionParams((completed.hwAcMask & (1u << ch)) != 0, completed.sampleRate);
            mc.condParams.rangeVpp = VoltageConverter::nominalRangeForCode(completed.channels.range_code[ch]);
            mc.condParams.cardRange = completed.cardRange;
        } else {
            mc.condParams = cd.conditionParams(cd.hwAcCoupled, rate);
        }
        ctx.memoryChannels.append(std::move(mc));
    }

    return ctx;
}

void MainWindow::openContinuityCheckDialog()
{
    const ContinuityCheckContext ctx = buildContinuityCheckContext();
    if (!ctx.isSmbRecord && ctx.memoryChannels.isEmpty()) {
        statusBar()->showMessage(QStringLiteral("当前没有可供检测的波形数据，请先采集波形或打开回放记录"), 4000);
        return;
    }
    if (!m_continuityDialog) {
        m_continuityDialog = new ContinuityCheckDialog(this);
        connect(m_continuityDialog, &ContinuityCheckDialog::jumpToEventRequested,
                this, &MainWindow::jumpToContinuityEvent);
    }
    // 内存缓冲或 <= 20M 点的记录自动立即开始检测；超大记录先展示范围选择，避免误触发长耗时全盘扫描
    const bool autoStart = !ctx.isSmbRecord ||
                           (ctx.smbRecord && ctx.smbRecord->totalPoints <= 20000000ULL);
    m_continuityDialog->setContext(ctx, autoStart);
    m_continuityDialog->show();
    m_continuityDialog->raise();
    m_continuityDialog->activateWindow();
}

void MainWindow::jumpToContinuityEvent(const ContinuityEvent &ev, bool isSmbRecord, double recommendedWindowMs)
{
    if (isSmbRecord) {
        if (m_stack && m_replayPage) m_stack->setCurrentWidget(m_replayPage);
        if (m_replayBrowser && m_recordPanel) m_replayBrowser->setCurrentWidget(m_recordPanel);
        if (m_recordPanel && m_recordPanel->jumpToRecordPoint(ev.channel, ev.sampleIndex, recommendedWindowMs)) {
            refreshFocusVerticalUi();
            refreshQuickBarHorizontalUi();
            statusBar()->showMessage(
                QStringLiteral("已定位到 %1 断点：样点 #%2（%3）")
                    .arg(ev.channelName)
                    .arg(QLocale().toString(ev.sampleIndex))
                    .arg(ScopeDsp::continuityAnomalyKindName(ev.kind)), 4500);
        }
        return;
    }

    WaveformWidget *plot = activePlot();
    if (!plot) return;
    if (ev.channel >= 0 && ev.channel < int(WD6522_CHANNEL_COUNT)) {
        if (!(plot->channelMask() & (1u << ev.channel)))
            plot->setChannelMask(plot->channelMask() | (1u << ev.channel));
        plot->setFocusChannel(ev.channel);
        refreshFocusVerticalUi();
    }

    const bool isLive = (m_stack && m_stack->currentWidget() == m_livePage);
    if (!isLive && plot->timeScaleMs() * 10.0 > recommendedWindowMs * 500.0) {
        // 离线文件回放允许直接缩小主时基至合适窗口，避免受 500x Zoom 上限限制
        const double scaleMs = qMax(0.00001, recommendedWindowMs / 10.0);
        const double spanMs = scaleMs * 10.0;
        const double dataEnd = plot->dataRightEdgeMs();
        const double dur = plot->timelineDurationMs();
        const double capStart = dataEnd - dur;
        double wantEnd = ev.timeMs + 0.5 * spanMs;
        if (dur > 0.0 && dur >= spanMs)
            wantEnd = qBound(capStart + spanMs, wantEnd, dataEnd);
        if (plot->zoomEnabled()) plot->setZoomEnabled(false);
        plot->setView(scaleMs, plot->verticalScale(), dataEnd - wantEnd, plot->verticalOffsetV());
    } else {
        const double halfSpan = qMax(0.00002, recommendedWindowMs * 0.22);
        plot->focusTimeRangeMs(ev.timeMs - halfSpan, ev.timeMs + halfSpan);
    }
    refreshQuickBarHorizontalUi();
    statusBar()->showMessage(
        QStringLiteral("已定位到 %1 断点：样点 #%2（%3）")
            .arg(ev.channelName)
            .arg(QLocale().toString(ev.sampleIndex))
            .arg(ScopeDsp::continuityAnomalyKindName(ev.kind)), 4500);
}
