#ifndef DEVICE_STORAGE_CONTROLLER_H
#define DEVICE_STORAGE_CONTROLLER_H

#include "frame_def.h"
#include "smb_record_reader.h"

#include <QDateTime>
#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QVector>
#include <functional>

class ConnectionSettingsDialog;
class QDialog;
class QLabel;
class QProgressBar;
class QPushButton;
class QToolButton;
class QWidget;

struct HostTelemetryInfo {
    bool valid = false;
    bool unsupported = false;
    bool connected = false;
    uint16_t boardId = 0;
    QString endpoint;
    host_telemetry_t raw{};
    QDateTime receivedUtc;
};

class DeviceStorageController : public QObject
{
    Q_OBJECT
public:
    struct Host {
        std::function<QString()> deviceAddress;
        std::function<QString()> effectiveShareRoot;
        std::function<int()> enabledChannelCount;
        std::function<quint64(QString *rateText)> currentBytesPerSec;
        std::function<bool()> isSessionArchiveRunning;
        std::function<void()> requestTelemetryRefresh;
        std::function<bool()> isHostConnected;
        std::function<bool()> canControlHost;
        std::function<void()> requestRestartService;
        std::function<void()> requestForceReboot;
    };

    explicit DeviceStorageController(QObject *parent = nullptr);
    ~DeviceStorageController() override;

    void setHost(const Host &host);
    QToolButton *createStatusButton(QWidget *parent);
    QToolButton *statusButton() const { return m_storageStatusBtn; }

    void setActiveConnectionDialog(ConnectionSettingsDialog *dlg);
    ConnectionSettingsDialog *activeConnectionDialog() const;

    const QVector<SmbShareEntry> &remoteShares() const { return m_remoteShares; }
    const QString &shareScanHost() const { return m_shareScanHost; }
    void clearRemoteShares() { m_remoteShares.clear(); }

    const SmbStorageInfo &lastStorageInfo() const { return m_lastStorageInfo; }
    void clearStorageInfo();

    const HostTelemetryInfo &lastHostTelemetry() const { return m_hostTelemetry; }
    void setHostTelemetry(const host_telemetry_t &telemetry, uint16_t boardId, const QString &endpoint);
    void setHostTelemetryUnsupported(uint16_t boardId, const QString &endpoint);
    void clearHostTelemetry();

    void refreshRemoteShares(const QString &hostOverride = {});
    void refreshStorageInfo(bool userInitiated = false);
    void setPollingActive(bool active);
    bool isStorageDialogVisible() const;
    void showStorageDialog(QWidget *parent);
    void updateUi();
    void shutdown();

signals:
    void statusMessage(const QString &message, int timeoutMs);
    void remoteSharesUpdated(const QString &host, const QVector<SmbShareEntry> &shares);
    void dialogVisibilityChanged(bool visible);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void updateStatusButtonUi();
    void updateDialogUi();

    Host m_host;
    QToolButton *m_storageStatusBtn = nullptr;
    QPointer<ConnectionSettingsDialog> m_connDialog;

    QFutureWatcher<SmbShareListResult> m_shareScanWatcher;
    QString m_shareScanHost;
    QString m_shareScanPendingHost;
    bool m_shareScanInFlight = false;
    QVector<SmbShareEntry> m_remoteShares;
    QString m_lastStatusBtnStyle;

    QFutureWatcher<SmbStorageInfo> m_storageWatcher;
    QTimer m_storageRefreshTimer;
    SmbStorageInfo m_lastStorageInfo;
    QString m_storageReadRoot;
    bool m_storageReadInFlight = false;
    bool m_storageReadPending = false;
    bool m_storageUserInitiated = false;

    HostTelemetryInfo m_hostTelemetry;

    QPointer<QDialog> m_storageDialog;
    QPointer<QLabel> m_healthDlgNode;
    QPointer<QLabel> m_healthDlgTemp;
    QPointer<QLabel> m_healthDlgNvmeTemp;
    QPointer<QProgressBar> m_healthDlgCpuBar;
    QPointer<QLabel> m_healthDlgLoad;
    QPointer<QProgressBar> m_healthDlgMemBar;
    QPointer<QLabel> m_healthDlgBootUp;
    QPointer<QLabel> m_healthDlgSvcUp;
    QPointer<QLabel> m_healthDlgTotalUp;
    QPointer<QLabel> m_healthDlgUpdated;
    QPointer<QLabel> m_healthDlgNote;

    QPointer<QLabel> m_storageDlgPath;
    QPointer<QLabel> m_storageDlgTotal;
    QPointer<QLabel> m_storageDlgUsed;
    QPointer<QLabel> m_storageDlgFree;
    QPointer<QLabel> m_storageDlgReserve;
    QPointer<QLabel> m_storageDlgUsable;
    QPointer<QLabel> m_storageDlgDuration;
    QPointer<QLabel> m_storageDlgUpdated;
    QPointer<QLabel> m_storageDlgNote;
    QPointer<QProgressBar> m_storageDlgBar;
    QPointer<QPushButton> m_storageDlgRefreshBtn;
    QPointer<QPushButton> m_hostDlgRestartBtn;
    QPointer<QPushButton> m_hostDlgRebootBtn;
};

#endif // DEVICE_STORAGE_CONTROLLER_H
