#include "connection_settings_dialog.h"

#include <QDir>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

namespace {
QString normalizeUnc(QString path)
{
    path = QDir::fromNativeSeparators(path.trimmed());
    while (path.endsWith(QLatin1Char('/')) && path.size() > 2) path.chop(1);
    return path;
}
} // namespace

ConnectionSettingsDialog::ConnectionSettingsDialog(const QString &address,
                                                   quint16 port,
                                                   const QString &sharePath,
                                                   TcpCommManager::ConnState connState,
                                                   const QVector<SmbShareEntry> &cachedShares,
                                                   const QString &cachedHost,
                                                   QWidget *parent)
    : QDialog(parent)
    , m_selectedSharePath(normalizeUnc(sharePath))
    , m_scannedHost(cachedHost.trimmed())
    , m_lastAppliedAddress(address.trimmed())
    , m_lastAppliedPort(port)
{
    setWindowTitle(QStringLiteral("设备连接与共享目录设置"));
    setMinimumSize(580, 560);
    setStyleSheet(QStringLiteral(
        "QDialog { background:#0D131D; color:#C4D3E3; }"
        "QGroupBox { border:1px solid #1E2B3D; border-radius:2px; margin-top:10px; padding-top:8px;"
        " color:#00D4EE; font-weight:bold; background:#0B1019; }"
        "QGroupBox::title { subcontrol-origin:margin; left:8px; padding:0 4px; background:#0B1019; }"
        "QLabel { color:#C4D3E3; font-weight:normal; }"
        "QLineEdit { background:#0D131D; color:#DCE7F3; border:1px solid #35475E;"
        " border-radius:2px; padding:3px 6px; min-height:22px; }"
        "QLineEdit:focus { border-color:#39A5C8; }"
        "QListWidget { background:#0A0E17; color:#C4D3E3; border:1px solid #1E2B3D; border-radius:2px; padding:2px; }"
        "QListWidget::item { padding:2px 4px; border-radius:2px; border:1px solid transparent; margin-bottom:2px; }"
        "QListWidget::item:hover { background:#152130; border-color:#2D4259; }"
        "QListWidget::item:selected { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:4px 12px; min-height:24px; font-weight:normal; }"
        "QPushButton:hover:enabled { border-color:#39A5C8; color:#EAF6FC; background:#1E2C3E; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; background:#101620; }"
        "QPushButton#connDlgConnectBtn { background:#184738; border-color:#358066; color:#D1F5E5; font-weight:bold; }"
        "QPushButton#connDlgConnectBtn:hover:enabled { background:#1F5947; border-color:#4EA886; }"
        "QPushButton#connDlgDiscoverBtn { background:#16384B; border-color:#328FB2; color:#D8F3FC; font-weight:bold; }"
        "QPushButton#connDlgDiscoverBtn:hover:enabled { background:#1D4B63; border-color:#4DC1EB; }"
        "QPushButton#connDlgApplyBtn { background:#1B455F; border-color:#39A5C8; color:#EAF6FC; font-weight:bold; }"
        "QPushButton#connDlgApplyBtn:hover:enabled { background:#215473; border-color:#5CC5ED; }"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(10);

    // 1. IP 与端口同屏编辑区
    auto *netBox = new QGroupBox(QStringLiteral("设备网络与连接（IP 与端口同时设置）"), this);
    auto *netLay = new QVBoxLayout(netBox);
    netLay->setContentsMargins(10, 10, 10, 10);
    netLay->setSpacing(8);

    auto *netRow = new QHBoxLayout;
    netRow->setSpacing(8);
    netRow->addWidget(new QLabel(QStringLiteral("设备 IP："), netBox));
    m_ipEdit = new QLineEdit(address.trimmed(), netBox);
    m_ipEdit->setObjectName(QStringLiteral("connDlgIpEdit"));
    m_ipEdit->setPlaceholderText(QStringLiteral("例如 192.168.0.100"));
    m_ipEdit->setMinimumWidth(155);
    netRow->addWidget(m_ipEdit, 1);

    netRow->addWidget(new QLabel(QStringLiteral("端口："), netBox));
    m_portSpin = new QSpinBox(netBox);
    m_portSpin->setObjectName(QStringLiteral("connDlgPortSpin"));
    m_portSpin->setRange(1, 65535);
    m_portSpin->setValue(port);
    m_portSpin->setMinimumSize(88, 26);
    netRow->addWidget(m_portSpin);

    m_connectBtn = new QPushButton(QStringLiteral("连接设备"), netBox);
    m_connectBtn->setObjectName(QStringLiteral("connDlgConnectBtn"));
    m_connectBtn->setAutoDefault(false);
    netRow->addWidget(m_connectBtn);
    netLay->addLayout(netRow);

    m_connStateLabel = new QLabel(netBox);
    m_connStateLabel->setObjectName(QStringLiteral("connDlgStateLabel"));
    netLay->addWidget(m_connStateLabel);
    root->addWidget(netBox);

    // 2. 局域网设备 UDP 广播发现区
    m_discovery = new DeviceDiscovery(this);
    auto *discBox = new QGroupBox(QStringLiteral("局域网设备发现（UDP 广播搜索）"), this);
    auto *discLay = new QVBoxLayout(discBox);
    discLay->setContentsMargins(10, 10, 10, 10);
    discLay->setSpacing(6);

    auto *discBar = new QHBoxLayout;
    discBar->setSpacing(8);
    m_discoverStatusLabel = new QLabel(
        QStringLiteral("点击“搜索设备”向同网段及本机端口发 UDP 探测，单击填入地址、双击直连"), discBox);
    m_discoverStatusLabel->setObjectName(QStringLiteral("connDlgDiscoverStatus"));
    m_discoverStatusLabel->setWordWrap(true);
    m_discoverBtn = new QPushButton(QStringLiteral("搜索设备"), discBox);
    m_discoverBtn->setObjectName(QStringLiteral("connDlgDiscoverBtn"));
    m_discoverBtn->setAutoDefault(false);
    m_setIpBtn = new QPushButton(QStringLiteral("修改设备 IP"), discBox);
    m_setIpBtn->setObjectName(QStringLiteral("connDlgSetIpBtn"));
    m_setIpBtn->setAutoDefault(false);
    m_setIpBtn->setEnabled(false);
    m_setIpBtn->setToolTip(QStringLiteral("向选中的下位机下发新 IP / 掩码 / 网关（需设备空闲）"));
    discBar->addWidget(m_discoverStatusLabel, 1);
    discBar->addWidget(m_setIpBtn);
    discBar->addWidget(m_discoverBtn);
    discLay->addLayout(discBar);

    m_deviceList = new QListWidget(discBox);
    m_deviceList->setObjectName(QStringLiteral("connDlgDeviceList"));
    m_deviceList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_deviceList->setMinimumHeight(94);
    m_deviceList->setMaximumHeight(148);
    discLay->addWidget(m_deviceList);
    root->addWidget(discBox);

    // 3. 目标设备 SMB 共享目录读取与点击选择区
    auto *shareBox = new QGroupBox(QStringLiteral("设备共享目录（连接后自动读取，点击选择）"), this);
    auto *shareLay = new QVBoxLayout(shareBox);
    shareLay->setContentsMargins(10, 10, 10, 10);
    shareLay->setSpacing(8);

    auto *topShareBar = new QHBoxLayout;
    topShareBar->setSpacing(8);
    m_shareStatusLabel = new QLabel(QStringLiteral("点击“连接设备”或“扫描共享目录”以读取目标可用目录"), shareBox);
    m_shareStatusLabel->setObjectName(QStringLiteral("connDlgShareStatus"));
    m_shareStatusLabel->setWordWrap(true);
    m_scanBtn = new QPushButton(QStringLiteral("扫描共享目录"), shareBox);
    m_scanBtn->setObjectName(QStringLiteral("connDlgScanBtn"));
    m_scanBtn->setAutoDefault(false);
    topShareBar->addWidget(m_shareStatusLabel, 1);
    topShareBar->addWidget(m_scanBtn);
    shareLay->addLayout(topShareBar);

    m_shareList = new QListWidget(shareBox);
    m_shareList->setObjectName(QStringLiteral("connDlgShareList"));
    m_shareList->setSelectionMode(QAbstractItemView::SingleSelection);
    shareLay->addWidget(m_shareList, 1);

    m_selectedShareLabel = new QLabel(shareBox);
    m_selectedShareLabel->setObjectName(QStringLiteral("connDlgSelectedShare"));
    m_selectedShareLabel->setWordWrap(true);
    m_selectedShareLabel->setStyleSheet(QStringLiteral(
        "background:#121924; border:1px solid #1E2B3D; border-radius:2px; padding:5px 8px; color:#8BC8E6;"));
    shareLay->addWidget(m_selectedShareLabel);
    root->addWidget(shareBox, 1);

    // 4. 底部确定/取消
    auto *btnRow = new QHBoxLayout;
    btnRow->setSpacing(8);
    auto *tip = new QLabel(QStringLiteral("提示：双击发现的设备可立即连接；点击共享列表选定存储目录。"), this);
    tip->setStyleSheet(QStringLiteral("color:#7F93AA; font-size:11px;"));
    m_applyBtn = new QPushButton(QStringLiteral("确定并应用"), this);
    m_applyBtn->setObjectName(QStringLiteral("connDlgApplyBtn"));
    m_applyBtn->setDefault(true);
    m_cancelBtn = new QPushButton(QStringLiteral("取消"), this);
    m_cancelBtn->setAutoDefault(false);
    btnRow->addWidget(tip, 1);
    btnRow->addWidget(m_applyBtn);
    btnRow->addWidget(m_cancelBtn);
    root->addLayout(btnRow);

    setConnectionState(connState, address.trimmed(), port);
    if (!cachedShares.isEmpty() && cachedHost.trimmed() == address.trimmed()) {
        SmbShareListResult initRes;
        initRes.host = cachedHost.trimmed();
        initRes.shares = cachedShares;
        applyShareScanResult(initRes);
    } else {
        updateSelectedSharePreview();
    }

    connect(m_ipEdit, &QLineEdit::textChanged, this, [this](const QString &text) {
        const QString clean = text.trimmed();
        if (clean != m_scannedHost) {
            m_shareList->clear();
            m_selectedSharePath.clear();
            m_shareStatusLabel->setStyleSheet(QStringLiteral("color:#F6BF72;"));
            m_shareStatusLabel->setText(QStringLiteral("设备 IP 已更改，请点击“连接设备”或“扫描共享目录”以读取新设备上的共享目录"));
            updateSelectedSharePreview();
        }
    });

    connect(m_connectBtn, &QPushButton::clicked, this, [this]() {
        QString ip;
        if (!validateIp(&ip, nullptr, true)) return;
        emit connectRequested(ip, static_cast<quint16>(m_portSpin->value()), m_selectedSharePath);
    });

    connect(m_discoverBtn, &QPushButton::clicked, this, &ConnectionSettingsDialog::startDeviceDiscovery);
    connect(m_setIpBtn, &QPushButton::clicked, this, &ConnectionSettingsDialog::openSetDeviceIpDialog);

    connect(m_discovery, &DeviceDiscovery::discoveryStarted, this,
            [this](quint16 targetPort, int probedInterfaces) {
        m_discoverBtn->setEnabled(false);
        m_discoverBtn->setText(QStringLiteral("搜索中..."));
        m_deviceList->clear();
        m_discoveredDevices.clear();
        updateSetIpButtonState();
        m_discoverStatusLabel->setStyleSheet(QStringLiteral("color:#79DBFF;"));
        if (probedInterfaces > 0) {
            m_discoverStatusLabel->setText(
                QStringLiteral("正在通过 %1 个活跃网口及本机回环探测 UDP 端口 %2 ...")
                    .arg(probedInterfaces).arg(targetPort));
        } else {
            m_discoverStatusLabel->setText(
                QStringLiteral("正在探测 UDP 端口 %1 ...").arg(targetPort));
        }
    });

    connect(m_discovery, &DeviceDiscovery::deviceFound, this, &ConnectionSettingsDialog::upsertDiscoveredDevice);
    connect(m_discovery, &DeviceDiscovery::deviceUpdated, this, &ConnectionSettingsDialog::upsertDiscoveredDevice);

    connect(m_discovery, &DeviceDiscovery::discoveryFinished, this,
            [this](const QVector<DiscoveredDevice> &devices) {
        m_discoverBtn->setEnabled(true);
        m_discoverBtn->setText(QStringLiteral("搜索设备"));
        updateSetIpButtonState();
        if (devices.isEmpty()) {
            m_discoverStatusLabel->setStyleSheet(QStringLiteral("color:#F6BF72;"));
            m_discoverStatusLabel->setText(
                QStringLiteral("未在 UDP 端口 %1 发现设备，请检查网线、同网段配置或防火墙")
                    .arg(devicePort()));
        } else {
            m_discoverStatusLabel->setStyleSheet(QStringLiteral("color:#79D6B2;"));
            m_discoverStatusLabel->setText(
                QStringLiteral("共发现 %1 台在线设备（单击填入/改 IP，双击立即连接）：")
                    .arg(devices.size()));
        }
    });

    connect(m_discovery, &DeviceDiscovery::setIpFinished, this,
            [this](bool ok, const QString &newIp, const QString &message) {
        m_discoverBtn->setEnabled(true);
        m_setIpBtn->setText(QStringLiteral("修改设备 IP"));
        updateSetIpButtonState();
        if (ok) {
            m_discoverStatusLabel->setStyleSheet(QStringLiteral("color:#79D6B2;"));
            m_discoverStatusLabel->setText(message);
            if (!newIp.isEmpty()) m_ipEdit->setText(newIp);
            QTimer::singleShot(700, this, &ConnectionSettingsDialog::startDeviceDiscovery);
        } else {
            m_discoverStatusLabel->setStyleSheet(QStringLiteral("color:#F6BF72;"));
            m_discoverStatusLabel->setText(message);
        }
    });

    connect(m_deviceList, &QListWidget::itemSelectionChanged, this,
            &ConnectionSettingsDialog::updateSetIpButtonState);

    connect(m_deviceList, &QListWidget::itemClicked, this, [this](QListWidgetItem *) {
        applySelectedDiscoveredDevice(false);
        updateSetIpButtonState();
    });

    connect(m_deviceList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *) {
        applySelectedDiscoveredDevice(true);
    });

    connect(m_scanBtn, &QPushButton::clicked, this, [this]() {
        QString ip;
        if (!validateIp(&ip, nullptr, true)) return;
        emit scanSharesRequested(ip);
    });

    connect(m_shareList, &QListWidget::itemSelectionChanged, this, [this]() {
        const auto *item = m_shareList->currentItem();
        if (!item) return;
        const QString unc = normalizeUnc(item->data(Qt::UserRole).toString());
        if (!unc.isEmpty()) {
            m_selectedSharePath = unc;
            updateSelectedSharePreview();
        }
    });

    connect(m_shareList, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        if (!item) return;
        const QString unc = normalizeUnc(item->data(Qt::UserRole).toString());
        if (!unc.isEmpty()) {
            m_selectedSharePath = unc;
            updateSelectedSharePreview();
        }
    });

    connect(m_shareList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        if (!item) return;
        const QString unc = normalizeUnc(item->data(Qt::UserRole).toString());
        if (!unc.isEmpty()) {
            m_selectedSharePath = unc;
            updateSelectedSharePreview();
            onApplyClicked();
        }
    });

    connect(m_applyBtn, &QPushButton::clicked, this, &ConnectionSettingsDialog::onApplyClicked);
    connect(m_cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
}

QString ConnectionSettingsDialog::deviceAddress() const
{
    return m_ipEdit ? m_ipEdit->text().trimmed() : QString();
}

quint16 ConnectionSettingsDialog::devicePort() const
{
    return m_portSpin ? static_cast<quint16>(m_portSpin->value()) : quint16(9000);
}

bool ConnectionSettingsDialog::validateIp(QString *cleanIp, QHostAddress *addrOut, bool showWarning)
{
    const QString text = deviceAddress();
    QHostAddress parsed;
    if (!parsed.setAddress(text) || parsed.protocol() != QAbstractSocket::IPv4Protocol) {
        if (showWarning)
            QMessageBox::warning(this, QStringLiteral("IPv4 地址无效"),
                                 QStringLiteral("请输入有效的设备 IPv4 地址（例如 192.168.0.100）。"));
        return false;
    }
    if (cleanIp) *cleanIp = text;
    if (addrOut) *addrOut = parsed;
    return true;
}

void ConnectionSettingsDialog::setConnectionState(TcpCommManager::ConnState state, const QString &host, quint16 port)
{
    m_lastAppliedAddress = host;
    m_lastAppliedPort = port;
    QString text;
    QString color = QStringLiteral("#AAB7C9");
    switch (state) {
    case TcpCommManager::Connected:
        text = QStringLiteral("● 已连接至 %1:%2").arg(host).arg(port);
        color = QStringLiteral("#79D6B2");
        m_connectBtn->setText(QStringLiteral("重新连接"));
        break;
    case TcpCommManager::Connecting:
        text = QStringLiteral("● 正在连接 %1:%2 ...").arg(host).arg(port);
        color = QStringLiteral("#F6BF72");
        m_connectBtn->setText(QStringLiteral("连接中..."));
        break;
    case TcpCommManager::Reconnecting:
        text = QStringLiteral("● 正在重连 %1:%2 ...").arg(host).arg(port);
        color = QStringLiteral("#F6BF72");
        m_connectBtn->setText(QStringLiteral("连接设备"));
        break;
    case TcpCommManager::Disconnected:
        text = QStringLiteral("● 未连接设备");
        color = QStringLiteral("#AAB7C9");
        m_connectBtn->setText(QStringLiteral("连接设备"));
        break;
    }
    m_connStateLabel->setText(text);
    m_connStateLabel->setStyleSheet(QStringLiteral("color:%1; font-weight:bold;").arg(color));
}

void ConnectionSettingsDialog::setShareScanning(const QString &host)
{
    m_scannedHost = host.trimmed();
    m_scanBtn->setEnabled(false);
    m_scanBtn->setText(QStringLiteral("扫描中..."));
    m_shareStatusLabel->setStyleSheet(QStringLiteral("color:#79DBFF;"));
    m_shareStatusLabel->setText(QStringLiteral("正在扫描 %1 上的 SMB 共享目录...").arg(m_scannedHost));
}

void ConnectionSettingsDialog::applyShareScanResult(const SmbShareListResult &result)
{
    m_scanBtn->setEnabled(true);
    m_scanBtn->setText(QStringLiteral("扫描共享目录"));

    const QString curIp = deviceAddress();
    if (!curIp.isEmpty() && !result.host.isEmpty() && result.host != curIp)
        return;

    m_scannedHost = result.host;
    m_shareList->clear();

    if (!result.error.isEmpty()) {
        m_shareStatusLabel->setStyleSheet(QStringLiteral("color:#F6BF72;"));
        m_shareStatusLabel->setText(QStringLiteral("%1（将使用默认 //%2/WD6522_RECORDS）")
                                        .arg(result.error, result.host));
        updateSelectedSharePreview();
        return;
    }

    if (result.shares.isEmpty()) {
        m_shareStatusLabel->setStyleSheet(QStringLiteral("color:#F6BF72;"));
        m_shareStatusLabel->setText(QStringLiteral("未在 %1 上发现可浏览的 SMB 共享目录").arg(result.host));
        updateSelectedSharePreview();
        return;
    }

    m_shareStatusLabel->setStyleSheet(QStringLiteral("color:#79D6B2;"));
    m_shareStatusLabel->setText(QStringLiteral("已在 %1 发现 %2 个共享目录，点击下方列表选择：")
                                    .arg(result.host).arg(result.shares.size()));

    int matchedRow = -1;
    int preferredRow = -1;
    for (int i = 0; i < result.shares.size(); ++i) {
        const SmbShareEntry &entry = result.shares.at(i);
        if (entry.isPreferred && preferredRow < 0) preferredRow = i;

        auto *item = new QListWidgetItem(m_shareList);
        item->setData(Qt::UserRole, entry.uncPath);
        item->setData(Qt::UserRole + 1, entry.name);
        item->setSizeHint(QSize(0, 42));

        auto *card = new QWidget(m_shareList);
        card->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        card->setStyleSheet(QStringLiteral("background:transparent;"));
        auto *textCol = new QVBoxLayout(card);
        textCol->setContentsMargins(6, 3, 6, 3);
        textCol->setSpacing(2);

        auto *topRow = new QHBoxLayout;
        topRow->setContentsMargins(0, 0, 0, 0);
        topRow->setSpacing(6);
        auto *nameLbl = new QLabel(entry.name, card);
        nameLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        nameLbl->setStyleSheet(QStringLiteral(
            "background:transparent; color:#EAF6FC; font-weight:bold; font-size:12px;"));
        topRow->addWidget(nameLbl);
        if (entry.isPreferred) {
            auto *badge = new QLabel(QStringLiteral("默认推荐"), card);
            badge->setAttribute(Qt::WA_TransparentForMouseEvents, true);
            badge->setStyleSheet(QStringLiteral(
                "background:#14362C; color:#8CE0BE; border:1px solid #2E7860;"
                " border-radius:2px; padding:0px 4px; font-size:10px; font-weight:bold;"));
            topRow->addWidget(badge);
        }
        topRow->addStretch(1);
        textCol->addLayout(topRow);

        const QString nativeUnc = QDir::toNativeSeparators(entry.uncPath);
        const QString subText = entry.comment.isEmpty()
            ? nativeUnc
            : QStringLiteral("%1 · %2").arg(nativeUnc, entry.comment);
        auto *subLbl = new QLabel(subText, card);
        subLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        subLbl->setStyleSheet(QStringLiteral(
            "background:transparent; color:#90ABC4; font-size:11px; font-weight:normal;"));
        textCol->addWidget(subLbl);

        m_shareList->setItemWidget(item, card);

        if (!m_selectedSharePath.isEmpty() &&
            normalizeUnc(m_selectedSharePath).compare(normalizeUnc(entry.uncPath), Qt::CaseInsensitive) == 0) {
            matchedRow = i;
        }
    }

    if (matchedRow < 0)
        matchedRow = (preferredRow >= 0) ? preferredRow : 0;

    if (matchedRow >= 0 && matchedRow < m_shareList->count()) {
        m_shareList->setCurrentRow(matchedRow);
        m_selectedSharePath = normalizeUnc(m_shareList->item(matchedRow)->data(Qt::UserRole).toString());
    }
    updateSelectedSharePreview();
}

void ConnectionSettingsDialog::startDeviceDiscovery()
{
    if (!m_discovery) return;
    m_discovery->startDiscovery(devicePort(), 1200);
}

void ConnectionSettingsDialog::upsertDiscoveredDevice(const DiscoveredDevice &dev)
{
    if (!m_deviceList) return;
    const QString key = dev.uniqueKey();
    m_discoveredDevices.insert(key, dev);
    QListWidgetItem *item = nullptr;
    for (int i = 0; i < m_deviceList->count(); ++i) {
        QListWidgetItem *cand = m_deviceList->item(i);
        if (cand && cand->data(Qt::UserRole + 2).toString() == key) {
            item = cand;
            break;
        }
    }
    if (!item) {
        item = new QListWidgetItem(m_deviceList);
        item->setSizeHint(QSize(0, 44));
    }

    item->setData(Qt::UserRole, dev.ip);
    item->setData(Qt::UserRole + 1, dev.port);
    item->setData(Qt::UserRole + 2, key);

    QStringList tipLines;
    tipLines << QStringLiteral("连接地址：%1:%2").arg(dev.ip).arg(dev.port);
    if (!dev.reportedIp.isEmpty() && dev.reportedIp != dev.ip)
        tipLines << QStringLiteral("设备上报 IP：%1").arg(dev.reportedIp);
    if (!dev.mac.isEmpty())
        tipLines << QStringLiteral("MAC：%1").arg(dev.mac);
    if (!dev.netmask.isEmpty())
        tipLines << QStringLiteral("子网掩码：%1").arg(dev.netmask);
    if (!dev.gateway.isEmpty())
        tipLines << QStringLiteral("默认网关：%1").arg(dev.gateway);
    if (dev.hasDeviceInfo) {
        tipLines << QStringLiteral("硬件规格：%1 通道 · ±%2 V 板卡")
                        .arg(dev.analogChannels)
                        .arg(dev.cardRange == 1 ? 40 : 10);
    }
    if (!dev.sourceIface.isEmpty())
        tipLines << QStringLiteral("探测网口：%1").arg(dev.sourceIface);
    if (dev.rttMs >= 0)
        tipLines << QStringLiteral("响应耗时：%1 ms").arg(dev.rttMs);
    item->setToolTip(tipLines.join(QLatin1Char('\n')));

    auto *card = new QWidget(m_deviceList);
    card->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    card->setStyleSheet(QStringLiteral("background:transparent;"));
    auto *col = new QVBoxLayout(card);
    col->setContentsMargins(6, 3, 6, 3);
    col->setSpacing(2);

    auto *topRow = new QHBoxLayout;
    topRow->setContentsMargins(0, 0, 0, 0);
    topRow->setSpacing(6);

    auto *addrLbl = new QLabel(QStringLiteral("%1:%2").arg(dev.ip).arg(dev.port), card);
    addrLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    addrLbl->setStyleSheet(QStringLiteral(
        "background:transparent; color:#EAF6FC; font-weight:bold; font-size:12px;"));
    topRow->addWidget(addrLbl);

    if (dev.hasDeviceInfo && dev.analogChannels > 0) {
        auto *hwBadge = new QLabel(
            QStringLiteral("%1CH · ±%2V").arg(dev.analogChannels).arg(dev.cardRange == 1 ? 40 : 10),
            card);
        hwBadge->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        hwBadge->setStyleSheet(QStringLiteral(
            "background:#133346; color:#7FD8F5; border:1px solid #2A7496;"
            " border-radius:2px; padding:0px 4px; font-size:10px; font-weight:bold;"));
        topRow->addWidget(hwBadge);
    }

    if (dev.isLoopback()) {
        auto *loBadge = new QLabel(QStringLiteral("本机/模拟"), card);
        loBadge->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        loBadge->setStyleSheet(QStringLiteral(
            "background:#352915; color:#F6BF72; border:1px solid #8A6427;"
            " border-radius:2px; padding:0px 4px; font-size:10px; font-weight:bold;"));
        topRow->addWidget(loBadge);
    }

    if (dev.ip == m_lastAppliedAddress && dev.port == m_lastAppliedPort) {
        auto *curBadge = new QLabel(QStringLiteral("当前地址"), card);
        curBadge->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        curBadge->setStyleSheet(QStringLiteral(
            "background:#14362C; color:#8CE0BE; border:1px solid #2E7860;"
            " border-radius:2px; padding:0px 4px; font-size:10px; font-weight:bold;"));
        topRow->addWidget(curBadge);
    }

    topRow->addStretch(1);

    if (dev.rttMs >= 0) {
        auto *rttLbl = new QLabel(QStringLiteral("%1 ms").arg(dev.rttMs), card);
        rttLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        rttLbl->setStyleSheet(QStringLiteral(
            "background:transparent; color:#7F93AA; font-size:10px;"));
        topRow->addWidget(rttLbl);
    }
    col->addLayout(topRow);

    QStringList metaParts;
    if (!dev.mac.isEmpty())
        metaParts << QStringLiteral("MAC %1").arg(dev.mac);
    if (!dev.netmask.isEmpty())
        metaParts << QStringLiteral("掩码 %1").arg(dev.netmask);
    if (!dev.gateway.isEmpty())
        metaParts << QStringLiteral("网关 %1").arg(dev.gateway);
    auto *subLbl = new QLabel(metaParts.join(QStringLiteral(" · ")), card);
    subLbl->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    subLbl->setStyleSheet(QStringLiteral(
        "background:transparent; color:#90ABC4; font-size:11px; font-weight:normal;"));
    col->addWidget(subLbl);

    m_deviceList->setItemWidget(item, card);
    updateSetIpButtonState();
}

void ConnectionSettingsDialog::updateSetIpButtonState()
{
    if (!m_setIpBtn || !m_deviceList || !m_discovery) return;
    const bool busy = m_discovery->isDiscovering() || m_discovery->isSettingIp();
    const auto *item = m_deviceList->currentItem();
    const QString key = item ? item->data(Qt::UserRole + 2).toString() : QString();
    const bool hasValidMac = !key.isEmpty() && m_discoveredDevices.contains(key) &&
                             !m_discoveredDevices.value(key).mac.isEmpty() &&
                             m_discoveredDevices.value(key).mac != QStringLiteral("00:00:00:00:00:00");
    m_setIpBtn->setEnabled(!busy && hasValidMac);
}

bool ConnectionSettingsDialog::sendRemoteIpToSelected(const QString &newIp,
                                                      const QString &newNetmask,
                                                      const QString &newGateway,
                                                      QString *errorOut)
{
    if (!m_deviceList || !m_discovery) {
        if (errorOut) *errorOut = QStringLiteral("设备发现模块未就绪");
        return false;
    }
    const auto *item = m_deviceList->currentItem();
    if (!item) {
        if (errorOut) *errorOut = QStringLiteral("请先在列表中选中要修改的设备");
        return false;
    }
    const QString key = item->data(Qt::UserRole + 2).toString();
    if (!m_discoveredDevices.contains(key)) {
        if (errorOut) *errorOut = QStringLiteral("未找到选中设备的网络信息");
        return false;
    }
    uint8_t ipBytes[4] = {};
    if (!DeviceDiscovery::parseIpv4(newIp, ipBytes) || ipBytes[0] == 0 || ipBytes[0] == 127 || ipBytes[0] >= 224) {
        if (errorOut) *errorOut = QStringLiteral("请输入有效的单播 IPv4 地址（例如 192.168.0.100）。");
        return false;
    }
    if (!DeviceDiscovery::isValidNetmask(newNetmask)) {
        if (errorOut) *errorOut = QStringLiteral("请输入有效的连续子网掩码（例如 255.255.255.0）。");
        return false;
    }
    const QString cleanGw = newGateway.trimmed();
    uint8_t gwBytes[4] = {};
    if (!cleanGw.isEmpty() && cleanGw != QStringLiteral("0.0.0.0") && !DeviceDiscovery::parseIpv4(cleanGw, gwBytes)) {
        if (errorOut) *errorOut = QStringLiteral("请输入有效的默认网关 IPv4 地址，或留空表示无网关。");
        return false;
    }

    m_discoverBtn->setEnabled(false);
    m_setIpBtn->setEnabled(false);
    m_setIpBtn->setText(QStringLiteral("下发中..."));
    m_discoverStatusLabel->setStyleSheet(QStringLiteral("color:#79DBFF;"));
    m_discoverStatusLabel->setText(
        QStringLiteral("正在向 %1 下发新 IP (%2) ...").arg(m_discoveredDevices.value(key).ip, newIp.trimmed()));

    m_discovery->sendRemoteSetIp(m_discoveredDevices.value(key), newIp.trimmed(), newNetmask.trimmed(), cleanGw, 2000);
    return true;
}

void ConnectionSettingsDialog::openSetDeviceIpDialog()
{
    if (!m_deviceList) return;
    const auto *item = m_deviceList->currentItem();
    if (!item) return;
    const QString key = item->data(Qt::UserRole + 2).toString();
    if (!m_discoveredDevices.contains(key)) return;
    const DiscoveredDevice dev = m_discoveredDevices.value(key);

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("修改下位机 IP 配置"));
    dlg.setMinimumWidth(420);
    dlg.setStyleSheet(styleSheet());

    auto *lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(14, 12, 14, 12);
    lay->setSpacing(10);

    auto *infoLbl = new QLabel(
        QStringLiteral("目标设备：%1:%2    MAC：%3").arg(dev.ip).arg(dev.port).arg(dev.mac), &dlg);
    infoLbl->setStyleSheet(QStringLiteral(
        "background:#121924; border:1px solid #1E2B3D; border-radius:2px; padding:6px 8px; color:#7FD8F5; font-weight:bold;"));
    lay->addWidget(infoLbl);

    auto *form = new QFormLayout;
    form->setSpacing(8);
    auto *ipEdit = new QLineEdit(dev.isLoopback() ? QStringLiteral("192.168.0.100") : dev.ip, &dlg);
    ipEdit->setPlaceholderText(QStringLiteral("例如 192.168.0.100"));
    auto *maskEdit = new QLineEdit(dev.netmask.isEmpty() ? QStringLiteral("255.255.255.0") : dev.netmask, &dlg);
    maskEdit->setPlaceholderText(QStringLiteral("例如 255.255.255.0"));
    auto *gwEdit = new QLineEdit(dev.gateway, &dlg);
    gwEdit->setPlaceholderText(QStringLiteral("可选，留空表示无网关（如 192.168.0.1）"));
    form->addRow(QStringLiteral("新 IPv4 地址："), ipEdit);
    form->addRow(QStringLiteral("子网掩码："), maskEdit);
    form->addRow(QStringLiteral("默认网关："), gwEdit);
    lay->addLayout(form);

    auto *hint = new QLabel(
        QStringLiteral("说明：下位机空闲时受理修改并自动持久化；改完后设备将切到新 IP，本窗口会自动填入新地址并重新搜索。"),
        &dlg);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color:#8CA1B8; font-size:11px;"));
    lay->addWidget(hint);

    auto *btnRow = new QHBoxLayout;
    btnRow->addStretch(1);
    auto *okBtn = new QPushButton(QStringLiteral("确认修改"), &dlg);
    okBtn->setObjectName(QStringLiteral("connDlgApplyBtn"));
    okBtn->setDefault(true);
    auto *cancelBtn = new QPushButton(QStringLiteral("取消"), &dlg);
    cancelBtn->setAutoDefault(false);
    btnRow->addWidget(okBtn);
    btnRow->addWidget(cancelBtn);
    lay->addLayout(btnRow);

    connect(cancelBtn, &QPushButton::clicked, &dlg, &QDialog::reject);
    connect(okBtn, &QPushButton::clicked, &dlg, [&]() {
        QString err;
        uint8_t ipB[4] = {};
        if (!DeviceDiscovery::parseIpv4(ipEdit->text(), ipB) || ipB[0] == 0 || ipB[0] == 127 || ipB[0] >= 224) {
            err = QStringLiteral("请输入有效的单播 IPv4 地址（例如 192.168.0.100）。");
        } else if (!DeviceDiscovery::isValidNetmask(maskEdit->text())) {
            err = QStringLiteral("请输入有效的连续子网掩码（例如 255.255.255.0）。");
        } else {
            const QString g = gwEdit->text().trimmed();
            uint8_t gwB[4] = {};
            if (!g.isEmpty() && g != QStringLiteral("0.0.0.0") && !DeviceDiscovery::parseIpv4(g, gwB))
                err = QStringLiteral("默认网关 IPv4 地址无效，或留空表示无网关。");
        }
        if (!err.isEmpty()) {
            QMessageBox::warning(&dlg, QStringLiteral("网络参数无效"), err);
            return;
        }
        dlg.accept();
    });

    if (dlg.exec() == QDialog::Accepted) {
        QString err;
        if (!sendRemoteIpToSelected(ipEdit->text(), maskEdit->text(), gwEdit->text(), &err)) {
            QMessageBox::warning(this, QStringLiteral("修改设备 IP 失败"), err);
        }
    }
}

void ConnectionSettingsDialog::applySelectedDiscoveredDevice(bool triggerConnect)
{
    if (!m_deviceList) return;
    const auto *item = m_deviceList->currentItem();
    if (!item) return;
    const QString ip = item->data(Qt::UserRole).toString().trimmed();
    const quint16 port = static_cast<quint16>(item->data(Qt::UserRole + 1).toUInt());
    if (ip.isEmpty()) return;

    m_ipEdit->setText(ip);
    if (port > 0) m_portSpin->setValue(port);

    if (triggerConnect) {
        emit connectRequested(ip, devicePort(), m_selectedSharePath);
    }
}

void ConnectionSettingsDialog::updateSelectedSharePreview()
{
    if (!m_selectedSharePath.isEmpty()) {
        m_selectedShareLabel->setText(QStringLiteral("当前选定共享目录：%1")
                                          .arg(QDir::toNativeSeparators(m_selectedSharePath)));
    } else {
        const QString ip = deviceAddress();
        const QString fallback = ip.isEmpty() ? QStringLiteral("未配置")
                                              : QDir::toNativeSeparators(QStringLiteral("//%1/WD6522_RECORDS").arg(ip));
        m_selectedShareLabel->setText(QStringLiteral("当前共享目录（默认）：%1").arg(fallback));
    }
}

void ConnectionSettingsDialog::onApplyClicked()
{
    if (!validateIp(nullptr, nullptr, true)) return;
    accept();
}
