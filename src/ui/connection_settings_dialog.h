#ifndef CONNECTION_SETTINGS_DIALOG_H
#define CONNECTION_SETTINGS_DIALOG_H

#include "device_discovery.h"
#include "smb_record_reader.h"
#include "tcp_comm_manager.h"

#include <QDialog>
#include <QHostAddress>
#include <QMap>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;

class ConnectionSettingsDialog : public QDialog
{
    Q_OBJECT
public:
    explicit ConnectionSettingsDialog(const QString &address,
                                      quint16 port,
                                      const QString &sharePath,
                                      TcpCommManager::ConnState connState,
                                      const QVector<SmbShareEntry> &cachedShares,
                                      const QString &cachedHost,
                                      QWidget *parent = nullptr);

    QString deviceAddress() const;
    quint16 devicePort() const;
    QString selectedSharePath() const { return m_selectedSharePath; }

    void setConnectionState(TcpCommManager::ConnState state, const QString &host, quint16 port);
    void setShareScanning(const QString &host);
    void applyShareScanResult(const SmbShareListResult &result);

    // 自动化验证辅助访问器
    QLineEdit *ipEdit() const { return m_ipEdit; }
    QSpinBox *portSpin() const { return m_portSpin; }
    QPushButton *connectButton() const { return m_connectBtn; }
    QPushButton *discoverButton() const { return m_discoverBtn; }
    QPushButton *setIpButton() const { return m_setIpBtn; }
    QListWidget *deviceList() const { return m_deviceList; }
    QLabel *discoveryStatusLabel() const { return m_discoverStatusLabel; }
    QPushButton *scanButton() const { return m_scanBtn; }
    QListWidget *shareList() const { return m_shareList; }
    QLabel *shareStatusLabel() const { return m_shareStatusLabel; }
    QLabel *selectedShareLabel() const { return m_selectedShareLabel; }

    bool sendRemoteIpToSelected(const QString &newIp,
                                const QString &newNetmask,
                                const QString &newGateway,
                                QString *errorOut = nullptr);

signals:
    void connectRequested(const QString &address, quint16 port, const QString &sharePath);
    void scanSharesRequested(const QString &host);

private:
    bool validateIp(QString *cleanIp = nullptr, QHostAddress *addrOut = nullptr, bool showWarning = true);
    void startDeviceDiscovery();
    void upsertDiscoveredDevice(const DiscoveredDevice &dev);
    void applySelectedDiscoveredDevice(bool triggerConnect);
    void openSetDeviceIpDialog();
    void updateSetIpButtonState();
    void updateSelectedSharePreview();
    void onApplyClicked();

    QLineEdit *m_ipEdit = nullptr;
    QSpinBox *m_portSpin = nullptr;
    QPushButton *m_connectBtn = nullptr;
    QLabel *m_connStateLabel = nullptr;

    DeviceDiscovery *m_discovery = nullptr;
    QPushButton *m_discoverBtn = nullptr;
    QPushButton *m_setIpBtn = nullptr;
    QLabel *m_discoverStatusLabel = nullptr;
    QListWidget *m_deviceList = nullptr;
    QMap<QString, DiscoveredDevice> m_discoveredDevices;

    QPushButton *m_scanBtn = nullptr;
    QLabel *m_shareStatusLabel = nullptr;
    QListWidget *m_shareList = nullptr;
    QLabel *m_selectedShareLabel = nullptr;

    QPushButton *m_applyBtn = nullptr;
    QPushButton *m_cancelBtn = nullptr;

    QString m_selectedSharePath;
    QString m_scannedHost;
    QString m_lastAppliedAddress;
    quint16 m_lastAppliedPort = 9000;
};

#endif // CONNECTION_SETTINGS_DIALOG_H
