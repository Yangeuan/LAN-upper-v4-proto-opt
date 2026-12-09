#include "device_storage_controller.h"

#include "connection_settings_dialog.h"
#include "scope_thread_pools.h"

#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>
#include <QtConcurrentRun>

namespace {

QString formatDurationSeconds(quint64 seconds)
{
    if (seconds == 0) return QStringLiteral("0 秒");
    const quint64 days = seconds / 86400ULL;
    const quint64 hours = (seconds % 86400ULL) / 3600ULL;
    const quint64 minutes = (seconds % 3600ULL) / 60ULL;
    const quint64 secs = seconds % 60ULL;
    if (days > 0)
        return QStringLiteral("%1 天 %2 小时 %3 分").arg(days).arg(hours).arg(minutes);
    if (hours > 0)
        return QStringLiteral("%1 小时 %2 分 %3 秒").arg(hours).arg(minutes).arg(secs);
    if (minutes > 0)
        return QStringLiteral("%1 分 %2 秒").arg(minutes).arg(secs);
    return QStringLiteral("%1 秒").arg(secs);
}

QString formatCompactUptime(quint64 seconds)
{
    const quint64 days = seconds / 86400ULL;
    const quint64 hours = (seconds % 86400ULL) / 3600ULL;
    const quint64 minutes = (seconds % 3600ULL) / 60ULL;
    if (days > 0)
        return QStringLiteral("%1d%2h").arg(days).arg(hours);
    if (hours > 0)
        return QStringLiteral("%1h%2m").arg(hours).arg(minutes);
    return QStringLiteral("%1m").arg(qMax<quint64>(1ULL, minutes));
}

QString formatTemp01C(int16_t t01c)
{
    return QStringLiteral("%1 ℃").arg(double(t01c) / 10.0, 0, 'f', 1);
}

const char *tempColorHex(int16_t t01c)
{
    if (t01c >= 850) return "#F07178";
    if (t01c >= 700) return "#F6BF72";
    return "#79D6B2";
}

QString tempSeverityLabel(int16_t t01c)
{
    if (t01c >= 850) return QStringLiteral("过热告警");
    if (t01c >= 700) return QStringLiteral("偏高");
    return QStringLiteral("正常");
}

QString formatMemMiB(uint32_t mib)
{
    if (mib >= 1024u)
        return QStringLiteral("%1 GiB").arg(double(mib) / 1024.0, 0, 'f', 2);
    return QStringLiteral("%1 MiB").arg(mib);
}

QString boardDisplayTag(uint16_t boardId)
{
    if (boardId == FRAME_BOARD_ID_WD7104) return QStringLiteral("高速采集模式（4路）");
    if (boardId == FRAME_BOARD_ID_WD6522) return QStringLiteral("低速采集模式（32路）");
    return QStringLiteral("未知采集模式");
}

int16_t primaryTemp01C(const host_telemetry_t &raw, bool *okOut)
{
    if ((raw.flags & FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID) &&
        raw.soc_temp_01c != FRAME_TELEMETRY_TEMP_INVALID) {
        if (okOut) *okOut = true;
        return raw.soc_temp_01c;
    }
    if ((raw.flags & FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID) &&
        raw.max_temp_01c != FRAME_TELEMETRY_TEMP_INVALID) {
        if (okOut) *okOut = true;
        return raw.max_temp_01c;
    }
    if (okOut) *okOut = false;
    return FRAME_TELEMETRY_TEMP_INVALID;
}

int16_t hottestTemp01C(const host_telemetry_t &raw, bool *okOut)
{
    bool ok = false;
    int16_t best = FRAME_TELEMETRY_TEMP_INVALID;
    auto consider = [&](bool valid, int16_t v) {
        if (!valid || v == FRAME_TELEMETRY_TEMP_INVALID) return;
        if (!ok || v > best) { best = v; ok = true; }
    };
    consider((raw.flags & FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID) != 0u, raw.soc_temp_01c);
    consider((raw.flags & FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID) != 0u, raw.max_temp_01c);
    consider((raw.flags & FRAME_TELEMETRY_FLAG_NVME_TEMP_VALID) != 0u, raw.nvme_temp_01c);
    if (okOut) *okOut = ok;
    return best;
}

} // namespace

DeviceStorageController::DeviceStorageController(QObject *parent)
    : QObject(parent)
{
    m_storageRefreshTimer.setInterval(10000);
    connect(&m_storageRefreshTimer, &QTimer::timeout, this, [this]() {
        if (m_host.isSessionArchiveRunning && m_host.isSessionArchiveRunning())
            refreshStorageInfo(false);
    });

    connect(&m_storageWatcher, &QFutureWatcher<SmbStorageInfo>::finished, this, [this]() {
        m_storageReadInFlight = false;
        const bool userInitiated = m_storageUserInitiated;
        m_storageUserInitiated = false;
        const SmbStorageInfo info = m_storageWatcher.result();
        const QString curRoot = m_host.effectiveShareRoot ? m_host.effectiveShareRoot() : QString();
        if (m_storageReadRoot == curRoot) {
            m_lastStorageInfo = info;
            updateUi();
            if (userInitiated && (!m_storageDialog || !m_storageDialog->isVisible())) {
                emit statusMessage(info.valid
                    ? QStringLiteral("设备可录剩余 %1 / 总 %2")
                          .arg(formatStorageBytes(info.usableBytes), formatStorageBytes(info.totalBytes))
                    : info.error, 4000);
            }
        }
        if (m_storageReadPending || m_storageReadRoot != curRoot) {
            m_storageReadPending = false;
            refreshStorageInfo(false);
        }
    });

    connect(&m_shareScanWatcher, &QFutureWatcher<SmbShareListResult>::finished, this, [this]() {
        m_shareScanInFlight = false;
        const SmbShareListResult res = m_shareScanWatcher.result();
        if (!m_shareScanPendingHost.isEmpty()) {
            const QString nextHost = m_shareScanPendingHost;
            m_shareScanPendingHost.clear();
            if (nextHost != res.host) {
                refreshRemoteShares(nextHost);
                return;
            }
        }
        if (!m_shareScanHost.isEmpty() && res.host != m_shareScanHost)
            return;
        const QString devAddr = m_host.deviceAddress ? m_host.deviceAddress().trimmed() : QString();
        if (res.host == devAddr) {
            m_remoteShares = res.shares;
            emit remoteSharesUpdated(res.host, res.shares);
            if (res.error.isEmpty() && !res.shares.isEmpty())
                refreshStorageInfo(false);
        }
        if (m_connDialog)
            m_connDialog->applyShareScanResult(res);
    });
}

DeviceStorageController::~DeviceStorageController()
{
    shutdown();
}

void DeviceStorageController::shutdown()
{
    m_storageRefreshTimer.stop();
    m_shareScanPendingHost.clear();
    m_shareScanInFlight = false;
    // 不阻塞等待可能卡在 Windows NetShareEnum 内的线程，断开信号防止悬空回调即可
    m_shareScanWatcher.disconnect(this);
    if (m_storageWatcher.isRunning()) m_storageWatcher.waitForFinished();
}

void DeviceStorageController::setHost(const Host &host)
{
    m_host = host;
}

QToolButton *DeviceStorageController::createStatusButton(QWidget *parent)
{
    if (!m_storageStatusBtn) {
        m_storageStatusBtn = new QToolButton(parent);
        m_storageStatusBtn->setObjectName(QStringLiteral("deviceStorageButton"));
        m_storageStatusBtn->setAutoRaise(true);
        m_storageStatusBtn->setCursor(Qt::PointingHandCursor);
        connect(m_storageStatusBtn, &QToolButton::clicked, this, [this, parent]() {
            showStorageDialog(parent);
        });
        updateStatusButtonUi();
    }
    return m_storageStatusBtn;
}

void DeviceStorageController::setActiveConnectionDialog(ConnectionSettingsDialog *dlg)
{
    m_connDialog = dlg;
}

ConnectionSettingsDialog *DeviceStorageController::activeConnectionDialog() const
{
    return m_connDialog.data();
}

void DeviceStorageController::clearStorageInfo()
{
    m_lastStorageInfo = {};
    updateUi();
}

void DeviceStorageController::setHostTelemetry(const host_telemetry_t &telemetry,
                                               uint16_t boardId, const QString &endpoint)
{
    m_hostTelemetry.valid = true;
    m_hostTelemetry.unsupported = false;
    m_hostTelemetry.connected = true;
    m_hostTelemetry.boardId = boardId;
    m_hostTelemetry.endpoint = endpoint;
    m_hostTelemetry.raw = telemetry;
    m_hostTelemetry.receivedUtc = QDateTime::currentDateTimeUtc();
    updateUi();
}

void DeviceStorageController::setHostTelemetryUnsupported(uint16_t boardId, const QString &endpoint)
{
    m_hostTelemetry = {};
    m_hostTelemetry.unsupported = true;
    m_hostTelemetry.connected = true;
    m_hostTelemetry.boardId = boardId;
    m_hostTelemetry.endpoint = endpoint;
    updateUi();
}

void DeviceStorageController::clearHostTelemetry()
{
    m_hostTelemetry = {};
    updateUi();
}

void DeviceStorageController::setPollingActive(bool active)
{
    if (active) m_storageRefreshTimer.start();
    else m_storageRefreshTimer.stop();
}

bool DeviceStorageController::isStorageDialogVisible() const
{
    return m_storageDialog && m_storageDialog->isVisible();
}

bool DeviceStorageController::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_storageDialog && event) {
        if (event->type() == QEvent::Show) emit dialogVisibilityChanged(true);
        else if (event->type() == QEvent::Hide) emit dialogVisibilityChanged(false);
    }
    return QObject::eventFilter(watched, event);
}

void DeviceStorageController::refreshRemoteShares(const QString &hostOverride)
{
    const QString baseAddr = m_host.deviceAddress ? m_host.deviceAddress() : QString();
    const QString host = (hostOverride.trimmed().isEmpty() ? baseAddr : hostOverride).trimmed();
    if (host.isEmpty()) return;
    if (m_shareScanInFlight) {
        if (host != m_shareScanHost) {
            m_shareScanPendingHost = host;
            m_shareScanHost = host;
        }
        if (m_connDialog) m_connDialog->setShareScanning(host);
        return;
    }
    m_shareScanInFlight = true;
    m_shareScanPendingHost.clear();
    m_shareScanHost = host;
    if (m_connDialog) m_connDialog->setShareScanning(host);
    m_shareScanWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::smbEnumPool(), [host]() {
        return listRemoteSmbShares(host);
    }));
}

void DeviceStorageController::refreshStorageInfo(bool userInitiated)
{
    const QString root = m_host.effectiveShareRoot ? m_host.effectiveShareRoot() : QString();
    if (root.isEmpty()) {
        m_lastStorageInfo = {};
        m_lastStorageInfo.error = QStringLiteral("未配置设备共享目录");
        updateUi();
        return;
    }
    if (m_storageReadInFlight) {
        m_storageReadPending = true;
        if (userInitiated) m_storageUserInitiated = true;
        return;
    }
    m_storageReadInFlight = true;
    m_storageReadPending = false;
    m_storageUserInitiated = userInitiated;
    m_storageReadRoot = root;
    updateUi();
    m_storageWatcher.setFuture(QtConcurrent::run(ScopeThreadPools::backgroundIoPool(), [root]() {
        return readSmbStorageInfo(root);
    }));
}

void DeviceStorageController::updateUi()
{
    updateStatusButtonUi();
    updateDialogUi();
}

void DeviceStorageController::updateStatusButtonUi()
{
    if (!m_storageStatusBtn) return;

    QString rateText;
    const quint64 bytesPerSec = m_host.currentBytesPerSec ? m_host.currentBytesPerSec(&rateText) : 0;
    const int chCount = m_host.enabledChannelCount ? m_host.enabledChannelCount() : 0;

    const bool hasHealth = m_hostTelemetry.valid;
    const bool hasStorage = m_lastStorageInfo.valid;

    // 1. 状态栏紧凑文本与严重度颜色
    QString text;
    const char *color = "#8598AE";
    bool bold = false;

    if (hasHealth) {
        const auto &t = m_hostTelemetry.raw;
        QStringList parts;
        bool hasTemp = false;
        const int16_t primTemp = primaryTemp01C(t, &hasTemp);
        if (hasTemp) {
            parts << QStringLiteral("%1℃").arg(double(primTemp) / 10.0, 0, 'f', 1);
        }
        if (t.flags & FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID) {
            parts << QStringLiteral("CPU %1%").arg(qRound(double(t.cpu_usage_01pct) / 10.0));
        } else if (t.flags & FRAME_TELEMETRY_FLAG_LOAD_VALID) {
            parts << QStringLiteral("负载 %1").arg(double(t.load_1m_x100) / 100.0, 0, 'f', 2);
        }
        if (hasStorage) {
            parts << QStringLiteral("余 %1").arg(formatStorageBytes(m_lastStorageInfo.usableBytes));
        } else if (t.flags & FRAME_TELEMETRY_FLAG_UPTIME_VALID) {
            parts << QStringLiteral("运行 %1").arg(formatCompactUptime(t.boot_uptime_s));
        }
        text = parts.isEmpty()
            ? QStringLiteral("下位机状态")
            : QStringLiteral("下位机: %1").arg(parts.join(QStringLiteral(" · ")));

        bool hasHot = false;
        const int16_t hotTemp = hottestTemp01C(t, &hasHot);
        const bool tempDanger = hasHot && hotTemp >= 850;
        const bool tempWarn = hasHot && hotTemp >= 700;
        const bool cpuWarn = (t.flags & FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID) && t.cpu_usage_01pct >= 900;
        const bool diskDanger = hasStorage && m_lastStorageInfo.usableBytes < (512ULL << 20);
        const bool diskWarn = hasStorage && m_lastStorageInfo.usableBytes < (2048ULL << 20);

        if (tempDanger || diskDanger) color = "#F07178";
        else if (tempWarn || cpuWarn || diskWarn) color = "#F6BF72";
        else color = "#65C69F";
        bold = true;
    } else if (hasStorage) {
        text = QStringLiteral("设备剩余: %1 / %2")
            .arg(formatStorageBytes(m_lastStorageInfo.usableBytes),
                 formatStorageBytes(m_lastStorageInfo.totalBytes));
        color = m_lastStorageInfo.usableBytes < (512ULL << 20) ? "#E07A84"
              : m_lastStorageInfo.usableBytes < (2048ULL << 20) ? "#E8B66D" : "#65C69F";
        bold = true;
    } else {
        text = m_storageReadInFlight
            ? QStringLiteral("下位机状态: 读取中...")
            : QStringLiteral("下位机状态: --");
        color = "#8598AE";
        bold = false;
    }

    m_storageStatusBtn->setText(text);
    const QString css = QStringLiteral(
        "QToolButton { color:%1; %2 background:#0F1824; border:1px solid #26394E;"
        " border-radius:10px; padding:1px 9px; font-size:11px; font-family:\"Consolas\", monospace; }"
        "QToolButton:hover { color:#FFFFFF; border-color:#38BDF8; background:#16222F; }")
        .arg(QLatin1String(color), bold ? QStringLiteral("font-weight:bold;") : QString());
    if (m_lastStatusBtnStyle != css) {
        m_lastStatusBtnStyle = css;
        m_storageStatusBtn->setStyleSheet(css);
    }

    // 2. 悬停提示：融合健康遥测与磁盘容量
    QStringList tipLines;
    if (hasHealth) {
        const auto &t = m_hostTelemetry.raw;
        tipLines << QStringLiteral("【下位机运行状态】%1 · %2")
            .arg(m_hostTelemetry.endpoint.isEmpty() ? QStringLiteral("已连接") : m_hostTelemetry.endpoint,
                 boardDisplayTag(m_hostTelemetry.boardId));
        if (t.flags & (FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID | FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID)) {
            QStringList tParts;
            if (t.flags & FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID)
                tParts << QStringLiteral("SoC %1").arg(formatTemp01C(t.soc_temp_01c));
            if (t.flags & FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID)
                tParts << QStringLiteral("最高 %1").arg(formatTemp01C(t.max_temp_01c));
            if (t.flags & FRAME_TELEMETRY_FLAG_NVME_TEMP_VALID)
                tParts << QStringLiteral("硬盘 %1").arg(formatTemp01C(t.nvme_temp_01c));
            tipLines << QStringLiteral("温度：%1").arg(tParts.join(QStringLiteral(" | ")));
        }
        if (t.flags & (FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID | FRAME_TELEMETRY_FLAG_LOAD_VALID)) {
            QStringList lParts;
            if (t.flags & FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID)
                lParts << QStringLiteral("CPU %1%").arg(double(t.cpu_usage_01pct) / 10.0, 0, 'f', 1);
            if (t.flags & FRAME_TELEMETRY_FLAG_LOAD_VALID)
                lParts << QStringLiteral("负载 %1 / %2 / %3 (%4核)")
                    .arg(double(t.load_1m_x100) / 100.0, 0, 'f', 2)
                    .arg(double(t.load_5m_x100) / 100.0, 0, 'f', 2)
                    .arg(double(t.load_15m_x100) / 100.0, 0, 'f', 2)
                    .arg(t.cpu_cores);
            tipLines << QStringLiteral("负载：%1").arg(lParts.join(QStringLiteral(" · ")));
        }
        if ((t.flags & FRAME_TELEMETRY_FLAG_MEM_VALID) && t.mem_total_mib > 0) {
            const int memPct = qBound(0, int(qRound(double(t.mem_used_mib) * 100.0 / double(t.mem_total_mib))), 100);
            tipLines << QStringLiteral("内存：%1 / %2 (%3%)")
                .arg(formatMemMiB(t.mem_used_mib), formatMemMiB(t.mem_total_mib)).arg(memPct);
        }
        if (t.flags & FRAME_TELEMETRY_FLAG_UPTIME_VALID) {
            tipLines << QStringLiteral("本次开机：%1 · 服务运行：%2")
                .arg(formatDurationSeconds(t.boot_uptime_s), formatDurationSeconds(t.service_uptime_s));
        }
        if (t.flags & FRAME_TELEMETRY_FLAG_TOTAL_TIME_VALID) {
            tipLines << QStringLiteral("累计使用：%1（累计启动 %2 次）")
                .arg(formatDurationSeconds(t.total_usage_s)).arg(t.boot_count);
        }
    }

    if (hasStorage) {
        if (!tipLines.isEmpty()) tipLines << QString();
        const auto &info = m_lastStorageInfo;
        const QString duration = bytesPerSec > 0
            ? formatDurationSeconds(info.usableBytes / bytesPerSec)
            : QStringLiteral("请先启用采集通道");
        const QString updated = info.updatedUtc.isValid()
            ? QStringLiteral("%1 (%2)").arg(
                  formatDisplayDateTime(info.updatedUtc, QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                  displayTimeZoneShortLabel(info.updatedUtc.toMSecsSinceEpoch() * 1000000LL))
            : QStringLiteral("--");
        const QString cfgSummary = bytesPerSec > 0
            ? QStringLiteral("%1 路 %2 · %3/s")
                  .arg(chCount)
                  .arg(rateText.isEmpty() ? QStringLiteral("--") : rateText,
                       formatStorageBytes(bytesPerSec))
            : QStringLiteral("%1 路 %2")
                  .arg(chCount)
                  .arg(rateText.isEmpty() ? QStringLiteral("--") : rateText);
        tipLines << QStringLiteral("【设备存储容量】%1").arg(info.shareRoot);
        tipLines << QStringLiteral("可录剩余：%1 / 总 %2（已用 %3，预留 %4）")
            .arg(formatStorageBytes(info.usableBytes), formatStorageBytes(info.totalBytes),
                 formatStorageBytes(info.usedBytes), formatStorageBytes(info.reserveBytes));
        tipLines << QStringLiteral("预计可录（%1）：%2").arg(cfgSummary, duration);
        tipLines << QStringLiteral("容量更新：%1").arg(updated);
    } else if (!hasHealth) {
        tipLines << (m_lastStorageInfo.error.isEmpty()
            ? QStringLiteral("点击查看下位机运行状态与设备剩余容量")
            : m_lastStorageInfo.error);
    }
    tipLines << QStringLiteral("点击打开「下位机状态与容量」详情面板");
    m_storageStatusBtn->setToolTip(tipLines.join(QLatin1Char('\n')));
}

void DeviceStorageController::updateDialogUi()
{
    if (!m_storageDialog) return;

    // ---- 1. 下位机运行状态与健康监控 ----
    if (m_hostTelemetry.valid) {
        const auto &t = m_hostTelemetry.raw;
        if (m_healthDlgNode) {
            const QString ep = m_hostTelemetry.endpoint.isEmpty()
                ? (m_host.deviceAddress ? m_host.deviceAddress() : QStringLiteral("--"))
                : m_hostTelemetry.endpoint;
            m_healthDlgNode->setText(QStringLiteral("%1 · %2").arg(ep, boardDisplayTag(m_hostTelemetry.boardId)));
            m_healthDlgNode->setStyleSheet(QStringLiteral("color:#EBF4FF; font-weight:bold;"));
        }
        if (m_healthDlgTemp) {
            bool hasSoc = (t.flags & FRAME_TELEMETRY_FLAG_SOC_TEMP_VALID) != 0u &&
                          t.soc_temp_01c != FRAME_TELEMETRY_TEMP_INVALID;
            bool hasMax = (t.flags & FRAME_TELEMETRY_FLAG_MAX_TEMP_VALID) != 0u &&
                          t.max_temp_01c != FRAME_TELEMETRY_TEMP_INVALID;
            if (hasSoc || hasMax) {
                const int16_t worst = (hasSoc && hasMax) ? qMax(t.soc_temp_01c, t.max_temp_01c)
                                                         : (hasSoc ? t.soc_temp_01c : t.max_temp_01c);
                QString s;
                if (hasSoc && hasMax) {
                    s = QStringLiteral("SoC %1  /  整机最高 %2  （%3）")
                        .arg(formatTemp01C(t.soc_temp_01c), formatTemp01C(t.max_temp_01c),
                             tempSeverityLabel(worst));
                } else {
                    s = QStringLiteral("%1  （%2）").arg(formatTemp01C(worst), tempSeverityLabel(worst));
                }
                m_healthDlgTemp->setText(s);
                m_healthDlgTemp->setStyleSheet(
                    QStringLiteral("color:%1; font-weight:bold;").arg(QLatin1String(tempColorHex(worst))));
            } else {
                m_healthDlgTemp->setText(QStringLiteral("--（设备未报告温度传感器）"));
                m_healthDlgTemp->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
            }
        }
        if (m_healthDlgNvmeTemp) {
            if ((t.flags & FRAME_TELEMETRY_FLAG_NVME_TEMP_VALID) &&
                t.nvme_temp_01c != FRAME_TELEMETRY_TEMP_INVALID) {
                const char *col = t.nvme_temp_01c >= 750 ? "#F07178"
                                : t.nvme_temp_01c >= 600 ? "#F6BF72" : "#79D6B2";
                m_healthDlgNvmeTemp->setText(QStringLiteral("%1").arg(formatTemp01C(t.nvme_temp_01c)));
                m_healthDlgNvmeTemp->setStyleSheet(
                    QStringLiteral("color:%1; font-weight:bold;").arg(QLatin1String(col)));
            } else {
                m_healthDlgNvmeTemp->setText(QStringLiteral("--（未检测到 NVMe 温度传感器）"));
                m_healthDlgNvmeTemp->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
            }
        }
        if (m_healthDlgCpuBar) {
            if (t.flags & FRAME_TELEMETRY_FLAG_CPU_USAGE_VALID) {
                const int pct = qBound(0, qRound(double(t.cpu_usage_01pct) / 10.0), 100);
                m_healthDlgCpuBar->setValue(pct);
                m_healthDlgCpuBar->setFormat(QStringLiteral("CPU %1%").arg(double(t.cpu_usage_01pct) / 10.0, 0, 'f', 1));
            } else {
                m_healthDlgCpuBar->setValue(0);
                m_healthDlgCpuBar->setFormat(QStringLiteral("采样中..."));
            }
        }
        if (m_healthDlgLoad) {
            if (t.flags & FRAME_TELEMETRY_FLAG_LOAD_VALID) {
                const QString coreStr = t.cpu_cores > 0
                    ? QStringLiteral("  （%1 核）").arg(t.cpu_cores) : QString();
                m_healthDlgLoad->setText(QStringLiteral("1分 %1  /  5分 %2  /  15分 %3%4")
                    .arg(double(t.load_1m_x100) / 100.0, 0, 'f', 2)
                    .arg(double(t.load_5m_x100) / 100.0, 0, 'f', 2)
                    .arg(double(t.load_15m_x100) / 100.0, 0, 'f', 2)
                    .arg(coreStr));
            } else {
                m_healthDlgLoad->setText(QStringLiteral("--"));
            }
        }
        if (m_healthDlgMemBar) {
            if ((t.flags & FRAME_TELEMETRY_FLAG_MEM_VALID) && t.mem_total_mib > 0) {
                const int pct = qBound(0, int(qRound(double(t.mem_used_mib) * 100.0 / double(t.mem_total_mib))), 100);
                m_healthDlgMemBar->setValue(pct);
                m_healthDlgMemBar->setFormat(QStringLiteral("%1 / %2  (%3%)")
                    .arg(formatMemMiB(t.mem_used_mib), formatMemMiB(t.mem_total_mib)).arg(pct));
            } else {
                m_healthDlgMemBar->setValue(0);
                m_healthDlgMemBar->setFormat(QStringLiteral("--"));
            }
        }
        if (m_healthDlgBootUp) {
            m_healthDlgBootUp->setText((t.flags & FRAME_TELEMETRY_FLAG_UPTIME_VALID)
                ? formatDurationSeconds(t.boot_uptime_s) : QStringLiteral("--"));
        }
        if (m_healthDlgSvcUp) {
            m_healthDlgSvcUp->setText(formatDurationSeconds(t.service_uptime_s));
        }
        if (m_healthDlgTotalUp) {
            if (t.flags & FRAME_TELEMETRY_FLAG_TOTAL_TIME_VALID) {
                m_healthDlgTotalUp->setText(QStringLiteral("%1  （累计启动 %2 次）")
                    .arg(formatDurationSeconds(t.total_usage_s)).arg(t.boot_count));
                m_healthDlgTotalUp->setStyleSheet(QStringLiteral("color:#7ECBE8; font-weight:bold;"));
            } else {
                m_healthDlgTotalUp->setText(QStringLiteral("--"));
                m_healthDlgTotalUp->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
            }
        }
        if (m_healthDlgUpdated) {
            const QString ts = m_hostTelemetry.receivedUtc.isValid()
                ? QStringLiteral("%1 (%2)").arg(
                      formatDisplayDateTime(m_hostTelemetry.receivedUtc, QStringLiteral("yyyy-MM-dd HH:mm:ss")),
                      displayTimeZoneShortLabel(m_hostTelemetry.receivedUtc.toMSecsSinceEpoch() * 1000000LL))
                : QStringLiteral("--");
            m_healthDlgUpdated->setText(ts);
        }
        if (m_healthDlgNote) {
            bool hasHot = false;
            const int16_t hot = hottestTemp01C(t, &hasHot);
            if (hasHot && hot >= 850) {
                m_healthDlgNote->setStyleSheet(QStringLiteral("color:#F07178;"));
                m_healthDlgNote->setText(QStringLiteral("警告：下位机芯片温度已超过 85 ℃，请检查机箱散热风道与环境温度！"));
            } else if (hasHot && hot >= 700) {
                m_healthDlgNote->setStyleSheet(QStringLiteral("color:#F6BF72;"));
                m_healthDlgNote->setText(QStringLiteral("提示：下位机温度偏高（≥70 ℃），高速连续录盘期间请关注散热状态。"));
            } else {
                m_healthDlgNote->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
                m_healthDlgNote->setText(QStringLiteral("面板打开时每 3 秒刷新，后台自动降频至 10~15 秒以节省资源 · 累计使用时长由下位机空闲/关机时安全落盘。"));
            }
        }
    } else {
        if (m_healthDlgNode) {
            const QString ep = m_hostTelemetry.endpoint.isEmpty()
                ? (m_host.deviceAddress ? m_host.deviceAddress() : QStringLiteral("--"))
                : m_hostTelemetry.endpoint;
            m_healthDlgNode->setText(m_hostTelemetry.connected
                ? QStringLiteral("%1 · %2").arg(ep, boardDisplayTag(m_hostTelemetry.boardId))
                : QStringLiteral("未连接下位机"));
            m_healthDlgNode->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
        }
        for (auto *lbl : {m_healthDlgTemp.data(), m_healthDlgNvmeTemp.data(), m_healthDlgLoad.data(),
                          m_healthDlgBootUp.data(), m_healthDlgSvcUp.data(), m_healthDlgTotalUp.data(),
                          m_healthDlgUpdated.data()}) {
            if (lbl) {
                lbl->setText(QStringLiteral("--"));
                lbl->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
            }
        }
        if (m_healthDlgCpuBar) { m_healthDlgCpuBar->setValue(0); m_healthDlgCpuBar->setFormat(QStringLiteral("--")); }
        if (m_healthDlgMemBar) { m_healthDlgMemBar->setValue(0); m_healthDlgMemBar->setFormat(QStringLiteral("--")); }
        if (m_healthDlgNote) {
            m_healthDlgNote->setStyleSheet(QStringLiteral("color:#F6BF72;"));
            m_healthDlgNote->setText(m_hostTelemetry.unsupported
                ? QStringLiteral("当前下位机服务版本不支持 0x71 系统遥测，请更新下位机采集服务后查看温度、负载与使用时长。")
                : QStringLiteral("连接下位机后将自动采集温度、CPU 负载、内存与累计使用时长。"));
        }
    }

    // ---- 1.5 下位机远程控制按钮状态 ----
    const bool connected = m_host.isHostConnected ? m_host.isHostConnected() : m_hostTelemetry.connected;
    const bool canCtrl = m_host.canControlHost ? m_host.canControlHost() : false;
    if (m_hostDlgRestartBtn) {
        m_hostDlgRestartBtn->setEnabled(canCtrl);
        m_hostDlgRestartBtn->setToolTip(canCtrl
            ? QStringLiteral("停止当前采集并重启下位机采集服务（约 3~5 秒自动恢复连接）")
            : (connected
                ? QStringLiteral("当前下位机服务版本不支持 0x72 远程重启，请更新下位机采集服务")
                : QStringLiteral("请先连接下位机后再执行远程重启")));
    }
    if (m_hostDlgRebootBtn) {
        m_hostDlgRebootBtn->setEnabled(canCtrl);
        m_hostDlgRebootBtn->setToolTip(canCtrl
            ? QStringLiteral("停止采集、落盘同步后强制重启下位机操作系统（约 25~40 秒恢复，板卡与驱动彻底复位）")
            : (connected
                ? QStringLiteral("当前下位机服务版本不支持 0x72 远程强制重启，请更新下位机采集服务")
                : QStringLiteral("请先连接下位机后再执行强制重启")));
    }

    // ---- 2. 设备存储容量与可录时长 ----
    const QString root = m_host.effectiveShareRoot ? m_host.effectiveShareRoot() : QString();
    if (m_storageDlgPath)
        m_storageDlgPath->setText(root.isEmpty() ? QStringLiteral("未配置") : QDir::toNativeSeparators(root));
    if (m_storageDlgRefreshBtn) {
        m_storageDlgRefreshBtn->setEnabled(!m_storageReadInFlight);
        m_storageDlgRefreshBtn->setText(m_storageReadInFlight ? QStringLiteral("读取中...") : QStringLiteral("刷新"));
    }

    if (!m_lastStorageInfo.valid) {
        for (auto *lbl : {m_storageDlgTotal.data(), m_storageDlgUsed.data(), m_storageDlgFree.data(),
                          m_storageDlgReserve.data(), m_storageDlgUsable.data(),
                          m_storageDlgDuration.data(), m_storageDlgUpdated.data()}) {
            if (lbl) lbl->setText(QStringLiteral("--"));
        }
        if (m_storageDlgBar) {
            m_storageDlgBar->setValue(0);
            m_storageDlgBar->setFormat(QStringLiteral("--"));
        }
        if (m_storageDlgNote) {
            m_storageDlgNote->setStyleSheet(QStringLiteral("color:#F6BF72;"));
            m_storageDlgNote->setText(m_storageReadInFlight
                ? QStringLiteral("正在从 SMB 共享目录读取 storage_info.json ...")
                : (m_lastStorageInfo.error.isEmpty() ? QStringLiteral("尚未读取到容量信息")
                                                     : m_lastStorageInfo.error));
        }
        return;
    }

    const auto &info = m_lastStorageInfo;
    if (m_storageDlgTotal) m_storageDlgTotal->setText(formatStorageBytes(info.totalBytes));
    if (m_storageDlgUsed) m_storageDlgUsed->setText(formatStorageBytes(info.usedBytes));
    if (m_storageDlgFree) m_storageDlgFree->setText(formatStorageBytes(info.freeBytes));
    if (m_storageDlgReserve) m_storageDlgReserve->setText(formatStorageBytes(info.reserveBytes));
    if (m_storageDlgUsable) {
        const char *color = info.usableBytes < (512ULL << 20) ? "#F07178"
            : info.usableBytes < (2048ULL << 20) ? "#F6BF72" : "#79D6B2";
        m_storageDlgUsable->setStyleSheet(QStringLiteral("color:%1; font-weight:bold;").arg(QLatin1String(color)));
        m_storageDlgUsable->setText(formatStorageBytes(info.usableBytes));
    }

    QString rateText = QStringLiteral("--");
    const quint64 bytesPerSec = m_host.currentBytesPerSec ? m_host.currentBytesPerSec(&rateText) : 0;
    const int chCount = m_host.enabledChannelCount ? m_host.enabledChannelCount() : 0;
    if (m_storageDlgDuration) {
        if (bytesPerSec > 0) {
            m_storageDlgDuration->setText(QStringLiteral("%1（%2 路 %3 · %4/s）")
                .arg(formatDurationSeconds(info.usableBytes / bytesPerSec))
                .arg(chCount)
                .arg(rateText.isEmpty() ? QStringLiteral("--") : rateText,
                     formatStorageBytes(bytesPerSec)));
        } else {
            m_storageDlgDuration->setText(QStringLiteral("--（请先启用至少一路通道）"));
        }
    }

    int usedPercent = 0;
    if (info.totalBytes > 0)
        usedPercent = qBound(0, int(qRound(double(info.usedBytes) * 100.0 / double(info.totalBytes))), 100);
    if (m_storageDlgBar) {
        m_storageDlgBar->setValue(usedPercent);
        m_storageDlgBar->setFormat(QStringLiteral("已用 %1%").arg(usedPercent));
    }

    QString updatedText = QStringLiteral("--");
    bool stale = false;
    if (info.updatedUtc.isValid()) {
        updatedText = QStringLiteral("%1 (%2)").arg(
            formatDisplayDateTime(info.updatedUtc, QStringLiteral("yyyy-MM-dd HH:mm:ss")),
            displayTimeZoneShortLabel(info.updatedUtc.toMSecsSinceEpoch() * 1000000LL));
        stale = info.updatedUtc.secsTo(QDateTime::currentDateTimeUtc()) > 120;
    }
    if (m_storageDlgUpdated) m_storageDlgUpdated->setText(updatedText);

    if (m_storageDlgNote) {
        if (info.usableBytes == 0) {
            m_storageDlgNote->setStyleSheet(QStringLiteral("color:#F07178;"));
            m_storageDlgNote->setText(QStringLiteral("可录空间已耗尽，请清理历史设备记录后再开始存储采集。"));
        } else if (stale) {
            m_storageDlgNote->setStyleSheet(QStringLiteral("color:#F6BF72;"));
            m_storageDlgNote->setText(QStringLiteral("提示：该容量信息时间戳距今已超过 2 分钟，请确认下位机运行状态或点击刷新。"));
        } else {
            m_storageDlgNote->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
            m_storageDlgNote->setText(QStringLiteral("数据来源：设备 SMB 共享目录中的 storage_info.json（已扣除下位机安全预留空间）。"));
        }
    }
}

void DeviceStorageController::showStorageDialog(QWidget *parent)
{
    if (!m_storageDialog) {
        auto *dlg = new QDialog(parent);
        dlg->setObjectName(QStringLiteral("deviceStatusAndStorageDialog"));
        dlg->setWindowTitle(QStringLiteral("下位机状态与容量"));
        dlg->setMinimumWidth(560);
        dlg->setStyleSheet(QStringLiteral(
            "QDialog { background:#0D131D; color:#C4D3E3; }"
            "QGroupBox { border:1px solid #1E2B3D; border-radius:3px; margin-top:10px; padding-top:8px;"
            " color:#38BDF8; font-weight:bold; background:#0B1019; }"
            "QGroupBox::title { subcontrol-origin:margin; left:10px; padding:0 5px; background:#0B1019; }"
            "QLabel { color:#C4D3E3; font-weight:normal; }"
            "QProgressBar { background:#0F1722; border:1px solid #35475E; border-radius:2px;"
            " text-align:center; color:#EAF6FC; min-height:19px; font-family:\"Consolas\", monospace; }"
            "QProgressBar::chunk { background:#245B7A; }"
            "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
            " border-radius:2px; padding:4px 14px; min-width:76px; }"
            "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; }"
            "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }"));

        auto *vbox = new QVBoxLayout(dlg);
        vbox->setContentsMargins(14, 12, 14, 12);
        vbox->setSpacing(10);

        auto addRowTo = [](QGridLayout *grid, QWidget *owner, int row, const QString &title,
                           QPointer<QLabel> &valueLabel) {
            auto *k = new QLabel(title, owner);
            k->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
            auto *v = new QLabel(QStringLiteral("--"), owner);
            v->setTextInteractionFlags(Qt::TextSelectableByMouse);
            v->setWordWrap(true);
            grid->addWidget(k, row, 0, Qt::AlignTop | Qt::AlignLeft);
            grid->addWidget(v, row, 1);
            valueLabel = v;
        };

        // Card 1: 下位机运行状态与健康监控
        auto *healthBox = new QGroupBox(QStringLiteral("下位机运行状态与健康监控"), dlg);
        auto *healthLay = new QVBoxLayout(healthBox);
        healthLay->setContentsMargins(12, 10, 12, 10);
        healthLay->setSpacing(8);

        auto *hGrid = new QGridLayout;
        hGrid->setHorizontalSpacing(14);
        hGrid->setVerticalSpacing(6);
        addRowTo(hGrid, healthBox, 0, QStringLiteral("节点与模式："), m_healthDlgNode);
        addRowTo(hGrid, healthBox, 1, QStringLiteral("主板 / SoC 温度："), m_healthDlgTemp);
        addRowTo(hGrid, healthBox, 2, QStringLiteral("NVMe 存储盘温度："), m_healthDlgNvmeTemp);

        auto *cpuKey = new QLabel(QStringLiteral("CPU 占用率："), healthBox);
        cpuKey->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
        m_healthDlgCpuBar = new QProgressBar(healthBox);
        m_healthDlgCpuBar->setRange(0, 100);
        hGrid->addWidget(cpuKey, 3, 0, Qt::AlignVCenter | Qt::AlignLeft);
        hGrid->addWidget(m_healthDlgCpuBar, 3, 1);

        addRowTo(hGrid, healthBox, 4, QStringLiteral("系统平均负载："), m_healthDlgLoad);

        auto *memKey = new QLabel(QStringLiteral("内存占用："), healthBox);
        memKey->setStyleSheet(QStringLiteral("color:#8FA9C0;"));
        m_healthDlgMemBar = new QProgressBar(healthBox);
        m_healthDlgMemBar->setRange(0, 100);
        hGrid->addWidget(memKey, 5, 0, Qt::AlignVCenter | Qt::AlignLeft);
        hGrid->addWidget(m_healthDlgMemBar, 5, 1);

        addRowTo(hGrid, healthBox, 6, QStringLiteral("本次开机时长："), m_healthDlgBootUp);
        addRowTo(hGrid, healthBox, 7, QStringLiteral("服务运行时长："), m_healthDlgSvcUp);
        addRowTo(hGrid, healthBox, 8, QStringLiteral("累计使用时长："), m_healthDlgTotalUp);
        addRowTo(hGrid, healthBox, 9, QStringLiteral("状态更新时间："), m_healthDlgUpdated);
        hGrid->setColumnStretch(1, 1);
        healthLay->addLayout(hGrid);

        m_healthDlgNote = new QLabel(healthBox);
        m_healthDlgNote->setWordWrap(true);
        healthLay->addWidget(m_healthDlgNote);
        vbox->addWidget(healthBox);

        // Card 2: 设备存储容量与可录时长
        auto *storeBox = new QGroupBox(QStringLiteral("设备存储容量与可录时长"), dlg);
        auto *storeLay = new QVBoxLayout(storeBox);
        storeLay->setContentsMargins(12, 10, 12, 10);
        storeLay->setSpacing(8);

        m_storageDlgBar = new QProgressBar(storeBox);
        m_storageDlgBar->setRange(0, 100);
        storeLay->addWidget(m_storageDlgBar);

        auto *sGrid = new QGridLayout;
        sGrid->setHorizontalSpacing(14);
        sGrid->setVerticalSpacing(6);
        addRowTo(sGrid, storeBox, 0, QStringLiteral("共享目录："), m_storageDlgPath);
        addRowTo(sGrid, storeBox, 1, QStringLiteral("磁盘总容量："), m_storageDlgTotal);
        addRowTo(sGrid, storeBox, 2, QStringLiteral("已用空间："), m_storageDlgUsed);
        addRowTo(sGrid, storeBox, 3, QStringLiteral("磁盘剩余："), m_storageDlgFree);
        addRowTo(sGrid, storeBox, 4, QStringLiteral("安全预留："), m_storageDlgReserve);
        addRowTo(sGrid, storeBox, 5, QStringLiteral("可录剩余："), m_storageDlgUsable);
        addRowTo(sGrid, storeBox, 6, QStringLiteral("预计可录时长："), m_storageDlgDuration);
        addRowTo(sGrid, storeBox, 7, QStringLiteral("更新时间："), m_storageDlgUpdated);
        sGrid->setColumnStretch(1, 1);
        storeLay->addLayout(sGrid);

        m_storageDlgNote = new QLabel(storeBox);
        m_storageDlgNote->setWordWrap(true);
        storeLay->addWidget(m_storageDlgNote);
        vbox->addWidget(storeBox);

        auto *btnRow = new QHBoxLayout;
        btnRow->setSpacing(8);
        m_hostDlgRestartBtn = new QPushButton(QStringLiteral("重启采集服务"), dlg);
        m_hostDlgRestartBtn->setObjectName(QStringLiteral("restartLowerServiceBtn"));
        m_hostDlgRestartBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#231D14; color:#F6BF72; border:1px solid #6E5225;"
            " border-radius:2px; padding:4px 12px; min-width:96px; }"
            "QPushButton:hover:enabled { background:#332818; border-color:#F6BF72; color:#FFF3DB; }"
            "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }"));
        m_hostDlgRebootBtn = new QPushButton(QStringLiteral("强制重启下位机"), dlg);
        m_hostDlgRebootBtn->setObjectName(QStringLiteral("forceRebootLowerBtn"));
        m_hostDlgRebootBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background:#271519; color:#F07178; border:1px solid #75303A;"
            " border-radius:2px; padding:4px 12px; min-width:108px; font-weight:bold; }"
            "QPushButton:hover:enabled { background:#3C1C22; border-color:#F07178; color:#FFE6E8; }"
            "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; font-weight:normal; }"));
        btnRow->addWidget(m_hostDlgRestartBtn);
        btnRow->addWidget(m_hostDlgRebootBtn);
        btnRow->addStretch(1);
        m_storageDlgRefreshBtn = new QPushButton(QStringLiteral("刷新"), dlg);
        auto *closeBtn = new QPushButton(QStringLiteral("关闭"), dlg);
        btnRow->addWidget(m_storageDlgRefreshBtn);
        btnRow->addWidget(closeBtn);
        vbox->addLayout(btnRow);

        connect(m_hostDlgRestartBtn, &QPushButton::clicked, this, [this]() {
            if (m_host.requestRestartService) m_host.requestRestartService();
        });
        connect(m_hostDlgRebootBtn, &QPushButton::clicked, this, [this]() {
            if (m_host.requestForceReboot) m_host.requestForceReboot();
        });
        connect(m_storageDlgRefreshBtn, &QPushButton::clicked, this, [this]() {
            if (m_host.requestTelemetryRefresh) m_host.requestTelemetryRefresh();
            refreshStorageInfo(true);
        });
        connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::close);
        dlg->installEventFilter(this);

        m_storageDialog = dlg;
    }

    updateDialogUi();
    m_storageDialog->show();
    m_storageDialog->raise();
    m_storageDialog->activateWindow();
    if (m_host.requestTelemetryRefresh) m_host.requestTelemetryRefresh();
    refreshStorageInfo(true);
}
