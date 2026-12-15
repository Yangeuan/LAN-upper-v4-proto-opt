#include "protocol_dock_widget.h"
#include "protocol_panel.h"
#include "scope_dsp.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIntValidator>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace {

void populateSerial32Channels(QComboBox *combo)
{
    for (int ch = 0; ch < 32; ++ch)
        combo->addItem(QStringLiteral("CH%1").arg(ch), ch);
}

void populateOptional32Channels(QComboBox *combo, const QString &disabledLabel)
{
    combo->addItem(disabledLabel, -1);
    for (int ch = 0; ch < 32; ++ch)
        combo->addItem(QStringLiteral("CH%1").arg(ch), ch);
}

QDoubleSpinBox *createThresholdSpin(QWidget *parent, double initialVal)
{
    auto *spin = new QDoubleSpinBox(parent);
    spin->setRange(-25.0, 25.0);
    spin->setDecimals(3);
    spin->setSingleStep(0.10);
    spin->setSuffix(QStringLiteral(" V"));
    spin->setValue(initialVal);
    return spin;
}

QString protoSegStyle(size_t index, size_t count, const QString &padding = QStringLiteral("2px 4px"))
{
    QString radius;
    if (count > 1) {
        if (index == 0) {
            radius = QStringLiteral("border-top-left-radius:4px; border-bottom-left-radius:4px;"
                                    " border-top-right-radius:0; border-bottom-right-radius:0; border-right:none;");
        } else if (index == count - 1) {
            radius = QStringLiteral("border-top-right-radius:4px; border-bottom-right-radius:4px;"
                                    " border-top-left-radius:0; border-bottom-left-radius:0; border-left:none;");
        } else {
            radius = QStringLiteral("border-radius:0;");
        }
    } else {
        radius = QStringLiteral("border-radius:4px;");
    }
    return QStringLiteral(
        "QPushButton { background:#0F1722; color:#94A3B8; border:1px solid #26374D;"
        " padding:%2; min-height:22px; font-size:11px; %1 }"
        "QPushButton:hover:enabled { border-color:#38BDF8; color:#F1F5F9; }"
        "QPushButton:checked { background:#133248; border-color:#38BDF8; color:#E0F4FF; font-weight:bold; }"
        "QPushButton:disabled { color:#4E5E72; border-color:#1C2736; background:#0B111A; }")
        .arg(radius, padding);
}

} // namespace

ProtocolDockWidget::ProtocolDockWidget(ProtocolPanel *liveTable,
                                       ProtocolPanel *replayTable,
                                       QWidget *parent)
    : QWidget(parent)
    , m_liveTable(liveTable)
    , m_replayTable(replayTable)
{
    setObjectName(QStringLiteral("protocolDockContent"));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_busStack = new QStackedWidget(this);
    layout->addWidget(m_busStack);

    auto *serialPage = new QWidget(m_busStack);
    auto *root = new QVBoxLayout(serialPage);
    root->setContentsMargins(4, 4, 4, 4);
    root->setSpacing(4);
    m_busStack->addWidget(serialPage);

    m_reservedPage = new QLabel(m_busStack);
    m_reservedPage->setObjectName(QStringLiteral("reservedDecodePage"));
    m_reservedPage->setAlignment(Qt::AlignCenter);
    m_reservedPage->setWordWrap(true);
    m_reservedPage->setMargin(12);
    m_reservedPage->setStyleSheet(QStringLiteral("color:#9EB2C7;"));
    m_busStack->addWidget(m_reservedPage);

    // 顶部操作摘要条
    auto *topBar = new QWidget(serialPage);
    topBar->setFixedHeight(28);
    auto *topLay = new QHBoxLayout(topBar);
    topLay->setContentsMargins(2, 0, 2, 0);
    topLay->setSpacing(8);

    m_summaryLabel = new QLabel(topBar);
    m_summaryLabel->setMinimumWidth(0);
    m_summaryLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_summaryLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
    topLay->addWidget(m_summaryLabel, 1);

    m_toggleCfgBtn = new QPushButton(QStringLiteral("配置参数 ◀"), topBar);
    m_toggleCfgBtn->setObjectName(QStringLiteral("protocolToggleConfigBtn"));
    m_toggleCfgBtn->setCheckable(true);
    m_toggleCfgBtn->setChecked(true);
    m_toggleCfgBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:3px 8px; }"
        "QPushButton:hover { border-color:#39A5C8; color:#EAF6FC; }"
        "QPushButton:checked { background:#142838; border-color:#39A5C8; color:#79DBFF; }"));
    connect(m_toggleCfgBtn, &QPushButton::toggled, this, &ProtocolDockWidget::setConfigVisible);
    topLay->addWidget(m_toggleCfgBtn);
    root->addWidget(topBar);

    // 主分栏：左/上为串口物理层与帧参数配置，右/下为解码表格
    m_splitter = new QSplitter(Qt::Horizontal, serialPage);
    m_splitter->setChildrenCollapsible(false);

    m_configScroll = new QScrollArea(m_splitter);
    m_configScroll->setWidgetResizable(true);
    m_configScroll->setFrameShape(QFrame::NoFrame);
    m_configScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_configScroll->setMinimumWidth(332);
    m_configScroll->setMaximumWidth(410);
    m_configScroll->setStyleSheet(QStringLiteral("QScrollArea { background:transparent; }"));

    auto *cfgPage = new QWidget(m_configScroll);
    cfgPage->setStyleSheet(QStringLiteral("QWidget { background:transparent; }"));
    auto *cfgRoot = new QVBoxLayout(cfgPage);
    cfgRoot->setContentsMargins(2, 2, 4, 2);
    cfgRoot->setSpacing(6);

    m_cfgStack = new QStackedWidget(cfgPage);
    cfgRoot->addWidget(m_cfgStack);

    m_serConfigBody = new QWidget(m_cfgStack);
    auto *bodyLay = new QVBoxLayout(m_serConfigBody);
    bodyLay->setContentsMargins(0, 0, 0, 0);
    bodyLay->setSpacing(6);

    // ---- 1. 总线与物理层 ----
    auto *busBox = new QGroupBox(QStringLiteral("总线与物理层"), m_serConfigBody);
    auto *busLay = new QVBoxLayout(busBox);
    busLay->setContentsMargins(8, 12, 8, 8);
    busLay->setSpacing(5);

    auto makeBusLbl = [busBox](const QString &text) -> QLabel * {
        auto *l = new QLabel(text, busBox);
        l->setFixedWidth(60);
        return l;
    };

    auto *topForm = new QFormLayout();
    topForm->setContentsMargins(0, 0, 0, 0);
    topForm->setSpacing(5);
    topForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    auto *protoRow = new QWidget(busBox);
    auto *protoLay = new QHBoxLayout(protoRow);
    protoLay->setContentsMargins(0, 0, 0, 0);
    protoLay->setSpacing(0);
    auto *protoGrp = new QButtonGroup(protoRow);
    protoGrp->setExclusive(true);
    const char *protoNames[4] = {"UART", "RS-232", "RS-485", "RS-422"};
    for (int i = 0; i < 4; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(protoNames[i]), protoRow);
        btn->setObjectName(QStringLiteral("serProtoBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(protoSegStyle(static_cast<size_t>(i), 4));
        m_serProtoBtns[i] = btn;
        protoGrp->addButton(btn, i);
        protoLay->addWidget(btn);
    }
    m_serProtoBtns[0]->setChecked(true);
    connect(protoGrp, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int idx) {
        m_serProtoIndex = qBound(0, idx, 3);
        SerialDecoderConfig cfg = serialConfig();
        cfg.applyProtocolPreset(static_cast<SerialProtocol>(m_serProtoIndex));
        syncSerialUi(cfg);
        emitSerialConfig();
    });
    topForm->addRow(makeBusLbl(QStringLiteral("协议类型")), protoRow);

    m_serDiffRowLabel = makeBusLbl(QStringLiteral("接线方式"));
    m_serDiffRow = new QWidget(busBox);
    auto *diffLay = new QHBoxLayout(m_serDiffRow);
    diffLay->setContentsMargins(0, 0, 0, 0);
    diffLay->setSpacing(0);
    auto *diffGrp = new QButtonGroup(m_serDiffRow);
    diffGrp->setExclusive(true);
    const char *diffNames[2] = {"单通道", "双通道 A−B"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(diffNames[i]), m_serDiffRow);
        btn->setObjectName(QStringLiteral("serDiffBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setStyleSheet(protoSegStyle(static_cast<size_t>(i), 2));
        m_serDiffBtns[i] = btn;
        diffGrp->addButton(btn, i);
        diffLay->addWidget(btn);
    }
    if (m_serDiffBtns[0]) {
        m_serDiffBtns[0]->setToolTip(QStringLiteral(
            "单通道直采：正接通道(+)、负接地为单端；正接通道(+)、负接通道(−)为硬件差分直采（RS-485/422 推荐）"));
    }
    if (m_serDiffBtns[1]) {
        m_serDiffBtns[1]->setToolTip(QStringLiteral(
            "双通道软件差分：将正相 A(+) 与负相 B(−) 分别接入两路通道，由上位机相减得到 A − B 差分信号"));
    }
    m_serDiffBtns[0]->setChecked(true);
    connect(diffGrp, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int idx) {
        Q_UNUSED(idx);
        updateSerialFieldVisibility();
        updateSummaryLabel();
        emitSerialConfig();
    });
    topForm->addRow(m_serDiffRowLabel, m_serDiffRow);

    auto *chALabel = makeBusLbl(QStringLiteral("信号通道"));
    chALabel->setObjectName(QStringLiteral("serChALabel"));
    m_serChACombo = new QComboBox(busBox);
    populateSerial32Channels(m_serChACombo);
    connect(m_serChACombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSerialConfig();
    });
    topForm->addRow(chALabel, m_serChACombo);

    m_serChBLabel = makeBusLbl(QStringLiteral("负相通道 B"));
    m_serChBWrap = new QWidget(busBox);
    auto *chBLay = new QHBoxLayout(m_serChBWrap);
    chBLay->setContentsMargins(0, 0, 0, 0);
    m_serChBCombo = new QComboBox(m_serChBWrap);
    populateSerial32Channels(m_serChBCombo);
    m_serChBCombo->setCurrentIndex(1);
    connect(m_serChBCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSerialConfig();
    });
    chBLay->addWidget(m_serChBCombo);
    topForm->addRow(m_serChBLabel, m_serChBWrap);
    busLay->addLayout(topForm);

    auto *rxContainer = new QWidget(busBox);
    rxContainer->setObjectName(QStringLiteral("serRxContainer"));
    auto *rxForm = new QFormLayout(rxContainer);
    rxForm->setContentsMargins(0, 0, 0, 0);
    rxForm->setSpacing(5);
    rxForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    m_serRxCheckLabel = makeBusLbl(QStringLiteral("全双工 RX"));
    m_serRxEnableCheck = new QCheckBox(QStringLiteral("同时解码 RX 通道"), rxContainer);
    m_serRxEnableCheck->setChecked(true);
    connect(m_serRxEnableCheck, &QCheckBox::toggled, this, [this]() {
        updateSerialFieldVisibility();
        emitSerialConfig();
    });
    rxForm->addRow(m_serRxCheckLabel, m_serRxEnableCheck);

    m_serRxChALabel = makeBusLbl(QStringLiteral("RX+(A) 通道"));
    m_serRxChAWrap = new QWidget(rxContainer);
    auto *rxALay = new QHBoxLayout(m_serRxChAWrap);
    rxALay->setContentsMargins(0, 0, 0, 0);
    m_serRxChACombo = new QComboBox(m_serRxChAWrap);
    populateSerial32Channels(m_serRxChACombo);
    m_serRxChACombo->setCurrentIndex(2);
    connect(m_serRxChACombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSerialConfig();
    });
    rxALay->addWidget(m_serRxChACombo);
    rxForm->addRow(m_serRxChALabel, m_serRxChAWrap);

    m_serRxChBLabel = makeBusLbl(QStringLiteral("RX−(B) 通道"));
    m_serRxChBWrap = new QWidget(rxContainer);
    auto *rxBLay = new QHBoxLayout(m_serRxChBWrap);
    rxBLay->setContentsMargins(0, 0, 0, 0);
    m_serRxChBCombo = new QComboBox(m_serRxChBWrap);
    populateSerial32Channels(m_serRxChBCombo);
    m_serRxChBCombo->setCurrentIndex(3);
    connect(m_serRxChBCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSerialConfig();
    });
    rxBLay->addWidget(m_serRxChBCombo);
    rxForm->addRow(m_serRxChBLabel, m_serRxChBWrap);
    busLay->addWidget(rxContainer);

    auto *botForm = new QFormLayout();
    botForm->setContentsMargins(0, 0, 0, 0);
    botForm->setSpacing(5);
    botForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    auto *threshRow = new QWidget(busBox);
    auto *threshLay = new QHBoxLayout(threshRow);
    threshLay->setContentsMargins(0, 0, 0, 0);
    threshLay->setSpacing(4);
    m_serThreshSpin = new QDoubleSpinBox(threshRow);
    m_serThreshSpin->setRange(-25.0, 25.0);
    m_serThreshSpin->setDecimals(3);
    m_serThreshSpin->setSingleStep(0.10);
    m_serThreshSpin->setSuffix(QStringLiteral(" V"));
    m_serThreshSpin->setValue(1.65);
    connect(m_serThreshSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        emitSerialConfig();
    });
    m_serAutoThreshBtn = new QPushButton(QStringLiteral("自动阈值"), threshRow);
    m_serAutoThreshBtn->setMinimumWidth(72);
    m_serAutoThreshBtn->setStyleSheet(QStringLiteral("padding:2px 6px; font-size:11px;"));
    connect(m_serAutoThreshBtn, &QPushButton::clicked, this, &ProtocolDockWidget::serialAutoThresholdRequested);
    threshLay->addWidget(m_serThreshSpin, 1);
    threshLay->addWidget(m_serAutoThreshBtn);
    botForm->addRow(makeBusLbl(QStringLiteral("判决阈值")), threshRow);

    m_serHystSpin = new QDoubleSpinBox(busBox);
    m_serHystSpin->setRange(0.0, 10.0);
    m_serHystSpin->setDecimals(3);
    m_serHystSpin->setSingleStep(0.05);
    m_serHystSpin->setSuffix(QStringLiteral(" V"));
    m_serHystSpin->setValue(0.20);
    connect(m_serHystSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        emitSerialConfig();
    });
    botForm->addRow(makeBusLbl(QStringLiteral("迟滞宽度")), m_serHystSpin);

    m_serInvertCheck = new QCheckBox(QStringLiteral("逻辑反转（低电平为 1）"), busBox);
    connect(m_serInvertCheck, &QCheckBox::toggled, this, [this]() {
        emitSerialConfig();
    });
    botForm->addRow(makeBusLbl(QStringLiteral("极性设置")), m_serInvertCheck);
    busLay->addLayout(botForm);

    bodyLay->addWidget(busBox);

    // ---- 2. 帧格式与显示 ----
    auto *fmtBox = new QGroupBox(QStringLiteral("帧格式与显示"), m_serConfigBody);
    auto *fmtForm = new QFormLayout(fmtBox);
    fmtForm->setContentsMargins(8, 12, 8, 8);
    fmtForm->setSpacing(5);
    fmtForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    auto *baudRow = new QWidget(fmtBox);
    auto *baudLay = new QHBoxLayout(baudRow);
    baudLay->setContentsMargins(0, 0, 0, 0);
    baudLay->setSpacing(4);
    m_serBaudCombo = new QComboBox(baudRow);
    m_serBaudCombo->setEditable(true);
    m_serBaudCombo->setInsertPolicy(QComboBox::NoInsert);
    m_serBaudCombo->setValidator(new QIntValidator(50, 50000000, m_serBaudCombo));
    for (int br : SerialDecoder::standardBaudRates())
        m_serBaudCombo->addItem(QString::number(br), br);
    m_serBaudCombo->setCurrentText(QStringLiteral("115200"));
    connect(m_serBaudCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateSummaryLabel();
        if (m_lastKnownSampleRate > 0.0)
            setSerialOversampleInfo(m_lastKnownSampleRate, serialConfig().baudRate);
        emitSerialConfig();
    });
    connect(m_serBaudCombo->lineEdit(), &QLineEdit::editingFinished, this, [this]() {
        updateSummaryLabel();
        if (m_lastKnownSampleRate > 0.0)
            setSerialOversampleInfo(m_lastKnownSampleRate, serialConfig().baudRate);
        emitSerialConfig();
    });
    m_serAutoBaudBtn = new QPushButton(QStringLiteral("自动探测"), baudRow);
    m_serAutoBaudBtn->setMinimumWidth(72);
    m_serAutoBaudBtn->setStyleSheet(QStringLiteral("padding:2px 6px; font-size:11px;"));
    connect(m_serAutoBaudBtn, &QPushButton::clicked, this, &ProtocolDockWidget::serialAutoBaudRequested);
    baudLay->addWidget(m_serBaudCombo, 1);
    baudLay->addWidget(m_serAutoBaudBtn);
    fmtForm->addRow(QStringLiteral("波特率"), baudRow);

    m_serOversampleLabel = new QLabel(QStringLiteral("等待采样数据"), fmtBox);
    m_serOversampleLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
    fmtForm->addRow(QStringLiteral("过采样倍比"), m_serOversampleLabel);

    auto *dpRow = new QWidget(fmtBox);
    auto *dpLay = new QHBoxLayout(dpRow);
    dpLay->setContentsMargins(0, 0, 0, 0);
    dpLay->setSpacing(4);
    m_serDataBitsCombo = new QComboBox(dpRow);
    for (int db = 5; db <= 9; ++db)
        m_serDataBitsCombo->addItem(QStringLiteral("%1 位").arg(db), db);
    m_serDataBitsCombo->setCurrentIndex(3);
    m_serParityCombo = new QComboBox(dpRow);
    m_serParityCombo->addItem(QStringLiteral("无校验"), static_cast<int>(SerialParity::None));
    m_serParityCombo->addItem(QStringLiteral("偶校验"), static_cast<int>(SerialParity::Even));
    m_serParityCombo->addItem(QStringLiteral("奇校验"), static_cast<int>(SerialParity::Odd));
    m_serParityCombo->addItem(QStringLiteral("固定 1"), static_cast<int>(SerialParity::Mark));
    m_serParityCombo->addItem(QStringLiteral("固定 0"), static_cast<int>(SerialParity::Space));
    connect(m_serDataBitsCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateSummaryLabel();
        emitSerialConfig();
    });
    connect(m_serParityCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateSummaryLabel();
        emitSerialConfig();
    });
    dpLay->addWidget(m_serDataBitsCombo, 1);
    dpLay->addWidget(m_serParityCombo, 1);
    fmtForm->addRow(QStringLiteral("数据 / 校验"), dpRow);

    auto *soRow = new QWidget(fmtBox);
    auto *soLay = new QHBoxLayout(soRow);
    soLay->setContentsMargins(0, 0, 0, 0);
    soLay->setSpacing(4);
    m_serStopBitsCombo = new QComboBox(soRow);
    m_serStopBitsCombo->addItem(QStringLiteral("1 位"), 1.0);
    m_serStopBitsCombo->addItem(QStringLiteral("1.5 位"), 1.5);
    m_serStopBitsCombo->addItem(QStringLiteral("2 位"), 2.0);
    m_serOrderCombo = new QComboBox(soRow);
    m_serOrderCombo->addItem(QStringLiteral("LSB 在前"), static_cast<int>(SerialBitOrder::LsbFirst));
    m_serOrderCombo->addItem(QStringLiteral("MSB 在前"), static_cast<int>(SerialBitOrder::MsbFirst));
    connect(m_serStopBitsCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateSummaryLabel();
        emitSerialConfig();
    });
    connect(m_serOrderCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSerialConfig();
    });
    soLay->addWidget(m_serStopBitsCombo, 1);
    soLay->addWidget(m_serOrderCombo, 1);
    fmtForm->addRow(QStringLiteral("停止 / 字节序"), soRow);

    auto *radixRow = new QWidget(fmtBox);
    auto *radixLay = new QHBoxLayout(radixRow);
    radixLay->setContentsMargins(0, 0, 0, 0);
    radixLay->setSpacing(0);
    auto *radixGrp = new QButtonGroup(radixRow);
    radixGrp->setExclusive(true);
    const char *radixNames[4] = {"Hex", "ASCII", "Dec", "Bin"};
    for (int i = 0; i < 4; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(radixNames[i]), radixRow);
        btn->setCheckable(true);
        btn->setStyleSheet(protoSegStyle(static_cast<size_t>(i), 4));
        m_serRadixBtns[i] = btn;
        radixGrp->addButton(btn, i);
        radixLay->addWidget(btn);
    }
    m_serRadixBtns[0]->setChecked(true);
    connect(radixGrp, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int idx) {
        m_serRadixIndex = qBound(0, idx, 3);
        updateSummaryLabel();
        emitSerialConfig();
    });
    fmtForm->addRow(QStringLiteral("显示进制"), radixRow);

    m_serGapSpin = new QDoubleSpinBox(fmtBox);
    m_serGapSpin->setRange(0.5, 50.0);
    m_serGapSpin->setDecimals(1);
    m_serGapSpin->setSingleStep(0.5);
    m_serGapSpin->setSuffix(QStringLiteral(" 字符"));
    m_serGapSpin->setValue(3.5);
    connect(m_serGapSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        emitSerialConfig();
    });
    fmtForm->addRow(QStringLiteral("分包间隔"), m_serGapSpin);

    m_serModbusCheck = new QCheckBox(QStringLiteral("启用 Modbus RTU 报文语义与 CRC16"), fmtBox);
    m_serModbusCheck->setObjectName(QStringLiteral("serModbusCheck"));
    m_serModbusCheck->setToolTip(QStringLiteral("在“按报文”视图中自动按 Modbus RTU 解析从站地址、功能码 01..06/0F/10、寄存器值并核验 IBM CRC-16"));
    connect(m_serModbusCheck, &QCheckBox::toggled, this, [this]() {
        emitSerialConfig();
    });
    fmtForm->addRow(QStringLiteral("应用层协议"), m_serModbusCheck);

    auto *ovCol = new QWidget(fmtBox);
    auto *ovLay = new QVBoxLayout(ovCol);
    ovLay->setContentsMargins(0, 0, 0, 0);
    ovLay->setSpacing(4);
    m_serShowBusCheck = new QCheckBox(QStringLiteral("显示总线解码轨"), ovCol);
    m_serShowBusCheck->setChecked(true);
    m_serShowThreshCheck = new QCheckBox(QStringLiteral("显示判决阈值线"), ovCol);
    m_serShowDiffCheck = new QCheckBox(QStringLiteral("显示差分波形 A−B"), ovCol);
    m_serShowDiffCheck->setChecked(true);
    connect(m_serShowBusCheck, &QCheckBox::toggled, this, [this]() { emitSerialConfig(); });
    connect(m_serShowThreshCheck, &QCheckBox::toggled, this, [this]() { emitSerialConfig(); });
    connect(m_serShowDiffCheck, &QCheckBox::toggled, this, [this]() { emitSerialConfig(); });
    ovLay->addWidget(m_serShowBusCheck);
    ovLay->addWidget(m_serShowThreshCheck);
    ovLay->addWidget(m_serShowDiffCheck);
    fmtForm->addRow(QStringLiteral("波形叠加"), ovCol);

    bodyLay->addWidget(fmtBox);
    m_cfgStack->addWidget(m_serConfigBody); // index 0: Serial

    // ---- SPI 配置页 (m_cfgStack index 1) ----
    m_spiConfigBody = new QWidget(m_cfgStack);
    auto *spiBodyLay = new QVBoxLayout(m_spiConfigBody);
    spiBodyLay->setContentsMargins(0, 0, 0, 0);
    spiBodyLay->setSpacing(6);

    auto makeSpiLbl = [](QWidget *parent, const QString &text) -> QLabel * {
        auto *l = new QLabel(text, parent);
        l->setFixedWidth(68);
        return l;
    };

    // SPI 1. 通道映射
    auto *spiMapBox = new QGroupBox(QStringLiteral("通道映射"), m_spiConfigBody);
    auto *spiMapForm = new QFormLayout(spiMapBox);
    spiMapForm->setContentsMargins(8, 12, 8, 8);
    spiMapForm->setSpacing(5);
    spiMapForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    m_spiSclkCombo = new QComboBox(spiMapBox);
    populateSerial32Channels(m_spiSclkCombo);
    m_spiSclkCombo->setCurrentIndex(0);
    connect(m_spiSclkCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSpiConfig();
    });
    spiMapForm->addRow(makeSpiLbl(spiMapBox, QStringLiteral("SCLK 时钟")), m_spiSclkCombo);

    m_spiMosiCombo = new QComboBox(spiMapBox);
    populateOptional32Channels(m_spiMosiCombo, QStringLiteral("禁用"));
    m_spiMosiCombo->setCurrentIndex(m_spiMosiCombo->findData(1));
    connect(m_spiMosiCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (!m_updating) {
            const int mosi = m_spiMosiCombo->currentData().toInt();
            const int miso = m_spiMisoCombo ? m_spiMisoCombo->currentData().toInt() : -1;
            if (mosi >= 0) {
                m_lastValidMosiCh = mosi;
            } else if (miso < 0 && m_spiMisoCombo) {
                const int sclk = m_spiSclkCombo ? m_spiSclkCombo->currentData().toInt() : 0;
                const int fallback = (m_lastValidMisoCh >= 0 && m_lastValidMisoCh != sclk)
                    ? m_lastValidMisoCh : (sclk == 2 ? 1 : 2);
                const QSignalBlocker b(m_spiMisoCombo);
                const int idx = m_spiMisoCombo->findData(fallback);
                if (idx >= 0) m_spiMisoCombo->setCurrentIndex(idx);
            }
        }
        updateSpiFieldVisibility();
        emitSpiConfig();
    });
    spiMapForm->addRow(makeSpiLbl(spiMapBox, QStringLiteral("MOSI 主发")), m_spiMosiCombo);

    m_spiMisoCombo = new QComboBox(spiMapBox);
    populateOptional32Channels(m_spiMisoCombo, QStringLiteral("禁用"));
    m_spiMisoCombo->setCurrentIndex(m_spiMisoCombo->findData(2));
    connect(m_spiMisoCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (!m_updating) {
            const int miso = m_spiMisoCombo->currentData().toInt();
            const int mosi = m_spiMosiCombo ? m_spiMosiCombo->currentData().toInt() : -1;
            if (miso >= 0) {
                m_lastValidMisoCh = miso;
            } else if (mosi < 0 && m_spiMosiCombo) {
                const int sclk = m_spiSclkCombo ? m_spiSclkCombo->currentData().toInt() : 0;
                const int fallback = (m_lastValidMosiCh >= 0 && m_lastValidMosiCh != sclk)
                    ? m_lastValidMosiCh : (sclk == 1 ? 2 : 1);
                const QSignalBlocker b(m_spiMosiCombo);
                const int idx = m_spiMosiCombo->findData(fallback);
                if (idx >= 0) m_spiMosiCombo->setCurrentIndex(idx);
            }
        }
        updateSpiFieldVisibility();
        emitSpiConfig();
    });
    spiMapForm->addRow(makeSpiLbl(spiMapBox, QStringLiteral("MISO 主收")), m_spiMisoCombo);

    m_spiCsCombo = new QComboBox(spiMapBox);
    populateOptional32Channels(m_spiCsCombo, QStringLiteral("无片选 (Timeout)"));
    m_spiCsCombo->setCurrentIndex(m_spiCsCombo->findData(3));
    connect(m_spiCsCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateSpiFieldVisibility();
        emitSpiConfig();
    });
    spiMapForm->addRow(makeSpiLbl(spiMapBox, QStringLiteral("CS 片选")), m_spiCsCombo);
    spiBodyLay->addWidget(spiMapBox);

    // SPI 2. 协议与帧格式
    auto *spiFmtBox = new QGroupBox(QStringLiteral("协议与帧格式"), m_spiConfigBody);
    auto *spiFmtForm = new QFormLayout(spiFmtBox);
    spiFmtForm->setContentsMargins(8, 12, 8, 8);
    spiFmtForm->setSpacing(5);
    spiFmtForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    auto *spiModeRow = new QWidget(spiFmtBox);
    auto *spiModeLay = new QHBoxLayout(spiModeRow);
    spiModeLay->setContentsMargins(0, 0, 0, 0);
    spiModeLay->setSpacing(0);
    auto *spiModeGrp = new QButtonGroup(spiModeRow);
    spiModeGrp->setExclusive(true);
    static const char *const kSpiModeTexts[4] = {
        "Mode 0\n(0,0)", "Mode 1\n(0,1)", "Mode 2\n(1,0)", "Mode 3\n(1,1)"
    };
    static const char *const kSpiModeTips[4] = {
        "Mode 0 (CPOL=0, CPHA=0)：SCLK 空闲为低电平，第 1 个边沿（上升沿）采样，下降沿切换",
        "Mode 1 (CPOL=0, CPHA=1)：SCLK 空闲为低电平，第 2 个边沿（下降沿）采样，上升沿切换",
        "Mode 2 (CPOL=1, CPHA=0)：SCLK 空闲为高电平，第 1 个边沿（下降沿）采样，上升沿切换",
        "Mode 3 (CPOL=1, CPHA=1)：SCLK 空闲为高电平，第 2 个边沿（上升沿）采样，下降沿切换"
    };
    for (int i = 0; i < 4; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kSpiModeTexts[i]), spiModeRow);
        btn->setObjectName(QStringLiteral("spiModeBtn%1").arg(i));
        btn->setCheckable(true);
        btn->setToolTip(QString::fromUtf8(kSpiModeTips[i]));
        btn->setStyleSheet(protoSegStyle(static_cast<size_t>(i), 4, QStringLiteral("2px 2px")));
        m_spiModeBtns[i] = btn;
        spiModeGrp->addButton(btn, i);
        spiModeLay->addWidget(btn);
    }
    m_spiModeBtns[0]->setChecked(true);
    connect(spiModeGrp, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int idx) {
        m_spiModeIndex = qBound(0, idx, 3);
        emitSpiConfig();
    });
    spiFmtForm->addRow(makeSpiLbl(spiFmtBox, QStringLiteral("SPI 模式")), spiModeRow);

    m_spiWordBitsCombo = new QComboBox(spiFmtBox);
    m_spiWordBitsCombo->setEditable(true);
    m_spiWordBitsCombo->setInsertPolicy(QComboBox::NoInsert);
    m_spiWordBitsCombo->setValidator(new QIntValidator(4, 32, m_spiWordBitsCombo));
    for (int wb : {8, 12, 16, 24, 32})
        m_spiWordBitsCombo->addItem(QString::number(wb), wb);
    m_spiWordBitsCombo->setCurrentText(QStringLiteral("8"));
    connect(m_spiWordBitsCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSpiConfig();
    });
    connect(m_spiWordBitsCombo->lineEdit(), &QLineEdit::editingFinished, this, [this]() {
        if (!m_updating && m_spiWordBitsCombo) {
            bool ok = false;
            int wb = m_spiWordBitsCombo->currentText().trimmed().toInt(&ok);
            wb = ok ? qBound(4, wb, 32) : 8;
            const QSignalBlocker b(m_spiWordBitsCombo);
            m_spiWordBitsCombo->setCurrentText(QString::number(wb));
        }
        emitSpiConfig();
    });
    spiFmtForm->addRow(makeSpiLbl(spiFmtBox, QStringLiteral("字长 (bits)")), m_spiWordBitsCombo);

    auto *spiOrderRow = new QWidget(spiFmtBox);
    auto *spiOrderLay = new QHBoxLayout(spiOrderRow);
    spiOrderLay->setContentsMargins(0, 0, 0, 0);
    spiOrderLay->setSpacing(0);
    auto *spiOrderGrp = new QButtonGroup(spiOrderRow);
    spiOrderGrp->setExclusive(true);
    static const char *const kSpiOrderNames[2] = {"LSB 在先", "MSB 在先"};
    for (int i = 0; i < 2; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(kSpiOrderNames[i]), spiOrderRow);
        btn->setCheckable(true);
        btn->setStyleSheet(protoSegStyle(static_cast<size_t>(i), 2));
        m_spiBitOrderBtns[i] = btn;
        spiOrderGrp->addButton(btn, i);
        spiOrderLay->addWidget(btn);
    }
    m_spiBitOrderBtns[1]->setChecked(true);
    connect(spiOrderGrp, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int idx) {
        m_spiBitOrderIndex = qBound(0, idx, 1);
        emitSpiConfig();
    });
    spiFmtForm->addRow(makeSpiLbl(spiFmtBox, QStringLiteral("位序")), spiOrderRow);

    m_spiCsPolLabel = makeSpiLbl(spiFmtBox, QStringLiteral("CS 极性"));
    m_spiCsPolCombo = new QComboBox(spiFmtBox);
    m_spiCsPolCombo->addItem(QStringLiteral("低有效 (Active Low)"), true);
    m_spiCsPolCombo->addItem(QStringLiteral("高有效 (Active High)"), false);
    m_spiCsPolCombo->setCurrentIndex(0);
    connect(m_spiCsPolCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        emitSpiConfig();
    });
    spiFmtForm->addRow(m_spiCsPolLabel, m_spiCsPolCombo);

    m_spiIdleTimeoutLabel = makeSpiLbl(spiFmtBox, QStringLiteral("空闲超时"));
    m_spiIdleTimeoutSpin = new QDoubleSpinBox(spiFmtBox);
    m_spiIdleTimeoutSpin->setRange(0.05, 10000.0);
    m_spiIdleTimeoutSpin->setDecimals(2);
    m_spiIdleTimeoutSpin->setSingleStep(0.5);
    m_spiIdleTimeoutSpin->setSuffix(QStringLiteral(" µs"));
    m_spiIdleTimeoutSpin->setValue(10.0);
    connect(m_spiIdleTimeoutSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        emitSpiConfig();
    });
    spiFmtForm->addRow(m_spiIdleTimeoutLabel, m_spiIdleTimeoutSpin);
    spiBodyLay->addWidget(spiFmtBox);

    // SPI 3. 电平判决
    auto *spiLvlBox = new QGroupBox(QStringLiteral("电平判决"), m_spiConfigBody);
    auto *spiLvlLay = new QVBoxLayout(spiLvlBox);
    spiLvlLay->setContentsMargins(8, 12, 8, 8);
    spiLvlLay->setSpacing(5);

    auto *spiLvlForm = new QFormLayout();
    spiLvlForm->setContentsMargins(0, 0, 0, 0);
    spiLvlForm->setSpacing(5);
    spiLvlForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    auto *spiThreshRow = new QWidget(spiLvlBox);
    auto *spiThreshLay = new QHBoxLayout(spiThreshRow);
    spiThreshLay->setContentsMargins(0, 0, 0, 0);
    spiThreshLay->setSpacing(4);
    m_spiThreshSpin = createThresholdSpin(spiThreshRow, 1.65);
    connect(m_spiThreshSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        emitSpiConfig();
    });
    m_spiPerChHintLabel = new QLabel(QStringLiteral("各通道独立"), spiThreshRow);
    m_spiPerChHintLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
    m_spiPerChHintLabel->setVisible(false);
    m_spiAutoThreshBtn = new QPushButton(QStringLiteral("自动阈值"), spiThreshRow);
    m_spiAutoThreshBtn->setFixedWidth(68);
    connect(m_spiAutoThreshBtn, &QPushButton::clicked, this, &ProtocolDockWidget::spiAutoThresholdRequested);
    spiThreshLay->addWidget(m_spiThreshSpin, 1);
    spiThreshLay->addWidget(m_spiPerChHintLabel, 1);
    spiThreshLay->addWidget(m_spiAutoThreshBtn);
    spiLvlForm->addRow(makeSpiLbl(spiLvlBox, QStringLiteral("判决阈值")), spiThreshRow);

    m_spiHystSpin = new QDoubleSpinBox(spiLvlBox);
    m_spiHystSpin->setRange(0.0, 10.0);
    m_spiHystSpin->setDecimals(3);
    m_spiHystSpin->setSingleStep(0.05);
    m_spiHystSpin->setSuffix(QStringLiteral(" V"));
    m_spiHystSpin->setValue(0.20);
    connect(m_spiHystSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
        emitSpiConfig();
    });
    spiLvlForm->addRow(makeSpiLbl(spiLvlBox, QStringLiteral("迟滞宽度")), m_spiHystSpin);

    m_spiPerChCheck = new QCheckBox(QStringLiteral("各通道独立阈值"), spiLvlBox);
    connect(m_spiPerChCheck, &QCheckBox::toggled, this, [this]() {
        updateSpiFieldVisibility();
        emitSpiConfig();
    });
    spiLvlForm->addRow(makeSpiLbl(spiLvlBox, QStringLiteral("阈值模式")), m_spiPerChCheck);
    spiLvlLay->addLayout(spiLvlForm);

    m_spiPerChWrap = new QWidget(spiLvlBox);
    auto *perChForm = new QFormLayout(m_spiPerChWrap);
    perChForm->setContentsMargins(0, 2, 0, 0);
    perChForm->setSpacing(5);
    perChForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    m_spiSclkThreshSpin = createThresholdSpin(m_spiPerChWrap, 1.65);
    m_spiMosiThreshSpin = createThresholdSpin(m_spiPerChWrap, 1.65);
    m_spiMisoThreshSpin = createThresholdSpin(m_spiPerChWrap, 1.65);
    m_spiCsThreshSpin   = createThresholdSpin(m_spiPerChWrap, 1.65);
    for (auto *sp : {m_spiSclkThreshSpin, m_spiMosiThreshSpin, m_spiMisoThreshSpin, m_spiCsThreshSpin}) {
        connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
            emitSpiConfig();
        });
    }
    perChForm->addRow(makeSpiLbl(m_spiPerChWrap, QStringLiteral("SCLK 阈值")), m_spiSclkThreshSpin);
    perChForm->addRow(makeSpiLbl(m_spiPerChWrap, QStringLiteral("MOSI 阈值")), m_spiMosiThreshSpin);
    perChForm->addRow(makeSpiLbl(m_spiPerChWrap, QStringLiteral("MISO 阈值")), m_spiMisoThreshSpin);
    perChForm->addRow(makeSpiLbl(m_spiPerChWrap, QStringLiteral("CS 阈值")), m_spiCsThreshSpin);
    m_spiPerChWrap->setVisible(false);
    spiLvlLay->addWidget(m_spiPerChWrap);
    spiBodyLay->addWidget(spiLvlBox);

    // SPI 4. 显示与信号质量
    auto *spiDispBox = new QGroupBox(QStringLiteral("显示与信号质量"), m_spiConfigBody);
    auto *spiDispForm = new QFormLayout(spiDispBox);
    spiDispForm->setContentsMargins(8, 12, 8, 8);
    spiDispForm->setSpacing(5);
    spiDispForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    auto *spiRadixRow = new QWidget(spiDispBox);
    auto *spiRadixLay = new QHBoxLayout(spiRadixRow);
    spiRadixLay->setContentsMargins(0, 0, 0, 0);
    spiRadixLay->setSpacing(0);
    auto *spiRadixGrp = new QButtonGroup(spiRadixRow);
    spiRadixGrp->setExclusive(true);
    for (int i = 0; i < 4; ++i) {
        auto *btn = new QPushButton(QString::fromUtf8(radixNames[i]), spiRadixRow);
        btn->setCheckable(true);
        btn->setStyleSheet(protoSegStyle(static_cast<size_t>(i), 4));
        m_spiRadixBtns[i] = btn;
        spiRadixGrp->addButton(btn, i);
        spiRadixLay->addWidget(btn);
    }
    m_spiRadixBtns[0]->setChecked(true);
    connect(spiRadixGrp, QOverload<int>::of(&QButtonGroup::buttonClicked), this, [this](int idx) {
        m_spiRadixIndex = qBound(0, idx, 3);
        emitSpiConfig();
    });
    spiDispForm->addRow(makeSpiLbl(spiDispBox, QStringLiteral("显示进制")), spiRadixRow);

    auto *spiOvCol = new QWidget(spiDispBox);
    auto *spiOvLay = new QVBoxLayout(spiOvCol);
    spiOvLay->setContentsMargins(0, 0, 0, 0);
    spiOvLay->setSpacing(4);
    m_spiShowBusCheck = new QCheckBox(QStringLiteral("在波形画布叠加 SPI 总线条带"), spiOvCol);
    m_spiShowBusCheck->setChecked(true);
    m_spiShowThreshCheck = new QCheckBox(QStringLiteral("显示电平判决阈值线"), spiOvCol);
    connect(m_spiShowBusCheck, &QCheckBox::toggled, this, [this]() { emitSpiConfig(); });
    connect(m_spiShowThreshCheck, &QCheckBox::toggled, this, [this]() { emitSpiConfig(); });
    spiOvLay->addWidget(m_spiShowBusCheck);
    spiOvLay->addWidget(m_spiShowThreshCheck);
    spiDispForm->addRow(makeSpiLbl(spiDispBox, QStringLiteral("波形叠加")), spiOvCol);

    m_spiSignalInfoLabel = new QLabel(QStringLiteral("等待采样数据"), spiDispBox);
    m_spiSignalInfoLabel->setWordWrap(true);
    m_spiSignalInfoLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
    spiDispForm->addRow(makeSpiLbl(spiDispBox, QStringLiteral("信号质量")), m_spiSignalInfoLabel);
    spiBodyLay->addWidget(spiDispBox);

    m_cfgStack->addWidget(m_spiConfigBody); // index 1: SPI

    auto makeRadixCombo = [](QWidget *parent) -> QComboBox * {
        auto *cb = new QComboBox(parent);
        cb->addItem(QStringLiteral("Hex"), int(SerialDisplayRadix::Hex));
        cb->addItem(QStringLiteral("ASCII"), int(SerialDisplayRadix::Ascii));
        cb->addItem(QStringLiteral("Dec"), int(SerialDisplayRadix::Dec));
        cb->addItem(QStringLiteral("Bin"), int(SerialDisplayRadix::Bin));
        return cb;
    };

    // ---- I²C 配置页 (m_cfgStack index 2) ----
    m_i2cConfigBody = new QWidget(m_cfgStack);
    {
        auto *lay = new QVBoxLayout(m_i2cConfigBody);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(6);
        auto *box = new QGroupBox(QStringLiteral("I²C 总线参数"), m_i2cConfigBody);
        auto *form = new QFormLayout(box);
        form->setContentsMargins(8, 12, 8, 8);
        form->setSpacing(5);

        m_i2cSclCombo = new QComboBox(box);
        populateSerial32Channels(m_i2cSclCombo);
        m_i2cSclCombo->setCurrentIndex(0);
        m_i2cSdaCombo = new QComboBox(box);
        populateSerial32Channels(m_i2cSdaCombo);
        m_i2cSdaCombo->setCurrentIndex(1);
        m_i2cOversampleLabel = new QLabel(QStringLiteral("等待采样数据"), box);
        m_i2cOversampleLabel->setWordWrap(true);
        m_i2cOversampleLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
        m_i2cSclThreshSpin = createThresholdSpin(box, 1.65);
        m_i2cSdaThreshSpin = createThresholdSpin(box, 1.65);
        m_i2cHystSpin = new QDoubleSpinBox(box);
        m_i2cHystSpin->setRange(0.0, 5.0);
        m_i2cHystSpin->setDecimals(3);
        m_i2cHystSpin->setSingleStep(0.05);
        m_i2cHystSpin->setSuffix(QStringLiteral(" V"));
        m_i2cHystSpin->setValue(0.20);
        auto *autoBtn = new QPushButton(QStringLiteral("自动阈值"), box);
        connect(autoBtn, &QPushButton::clicked, this, &ProtocolDockWidget::busAutoThresholdRequested);
        m_i2cIncludeRwCheck = new QCheckBox(QStringLiteral("地址含 R/W 位（8-bit 显示）"), box);
        m_i2cRadixCombo = makeRadixCombo(box);
        m_i2cShowBusCheck = new QCheckBox(QStringLiteral("叠加 I²C 总线条带"), box);
        m_i2cShowBusCheck->setChecked(true);
        m_i2cShowThreshCheck = new QCheckBox(QStringLiteral("显示判决阈值线"), box);

        form->addRow(QStringLiteral("SCL 时钟"), m_i2cSclCombo);
        form->addRow(QStringLiteral("SDA 数据"), m_i2cSdaCombo);
        form->addRow(QStringLiteral("采样率护栏"), m_i2cOversampleLabel);
        form->addRow(QStringLiteral("SCL 阈值"), m_i2cSclThreshSpin);
        form->addRow(QStringLiteral("SDA 阈值"), m_i2cSdaThreshSpin);
        form->addRow(QStringLiteral("迟滞宽度"), m_i2cHystSpin);
        form->addRow(QStringLiteral("快速校准"), autoBtn);
        form->addRow(QStringLiteral("地址格式"), m_i2cIncludeRwCheck);
        form->addRow(QStringLiteral("显示进制"), m_i2cRadixCombo);
        form->addRow(QStringLiteral("波形叠加"), m_i2cShowBusCheck);
        form->addRow(QStringLiteral("阈值参考"), m_i2cShowThreshCheck);
        lay->addWidget(box);

        for (auto *cb : {m_i2cSclCombo, m_i2cSdaCombo, m_i2cRadixCombo})
            connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { emitI2cConfig(); });
        for (auto *sp : {m_i2cSclThreshSpin, m_i2cSdaThreshSpin, m_i2cHystSpin})
            connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() { emitI2cConfig(); });
        for (auto *ck : {m_i2cIncludeRwCheck, m_i2cShowBusCheck, m_i2cShowThreshCheck})
            connect(ck, &QCheckBox::toggled, this, [this]() { emitI2cConfig(); });
    }
    m_cfgStack->addWidget(m_i2cConfigBody); // index 2: I2C

    // ---- CAN 2.0A/2.0B 配置页 (m_cfgStack index 3) ----
    m_canConfigBody = new QWidget(m_cfgStack);
    {
        auto *lay = new QVBoxLayout(m_canConfigBody);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(6);
        auto *box = new QGroupBox(QStringLiteral("CAN 2.0A / 2.0B 参数"), m_canConfigBody);
        auto *form = new QFormLayout(box);
        form->setContentsMargins(8, 12, 8, 8);
        form->setSpacing(5);

        m_canDiffCheck = new QCheckBox(QStringLiteral("差分模式 (CAN_H − CAN_L)"), box);
        m_canChACombo = new QComboBox(box);
        populateSerial32Channels(m_canChACombo);
        m_canChACombo->setCurrentIndex(0);
        m_canChBCombo = new QComboBox(box);
        populateSerial32Channels(m_canChBCombo);
        m_canChBCombo->setCurrentIndex(1);
        m_canChBCombo->setEnabled(false);

        m_canBitrateCombo = new QComboBox(box);
        m_canBitrateCombo->setEditable(true);
        m_canBitrateCombo->setValidator(new QIntValidator(5000, 5000000, m_canBitrateCombo));
        for (int br : {50000, 100000, 125000, 250000, 500000, 1000000})
            m_canBitrateCombo->addItem(QString::number(br), br);
        m_canBitrateCombo->setCurrentText(QStringLiteral("500000"));

        m_canOversampleLabel = new QLabel(QStringLiteral("等待采样数据"), box);
        m_canOversampleLabel->setWordWrap(true);
        m_canOversampleLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));

        m_canSamplePtSpin = new QDoubleSpinBox(box);
        m_canSamplePtSpin->setRange(50.0, 90.0);
        m_canSamplePtSpin->setDecimals(1);
        m_canSamplePtSpin->setSuffix(QStringLiteral(" %"));
        m_canSamplePtSpin->setValue(75.0);

        m_canThreshSpin = createThresholdSpin(box, 1.50);
        m_canHystSpin = new QDoubleSpinBox(box);
        m_canHystSpin->setRange(0.0, 5.0);
        m_canHystSpin->setDecimals(3);
        m_canHystSpin->setSingleStep(0.05);
        m_canHystSpin->setSuffix(QStringLiteral(" V"));
        m_canHystSpin->setValue(0.20);
        m_canInvertCheck = new QCheckBox(QStringLiteral("高电平为显性(0)（差分推荐）"), box);
        auto *autoBtn = new QPushButton(QStringLiteral("自动阈值"), box);
        connect(autoBtn, &QPushButton::clicked, this, &ProtocolDockWidget::busAutoThresholdRequested);

        m_canDbcCheck = new QCheckBox(QStringLiteral("可选：加载外部 DBC 信号库"), box);
        m_canDbcCheck->setObjectName(QStringLiteral("canDbcCheck"));
        auto *dbcRow = new QWidget(box);
        dbcRow->setVisible(false);
        auto *dbcLay = new QHBoxLayout(dbcRow);
        dbcLay->setContentsMargins(0, 0, 0, 0);
        dbcLay->setSpacing(4);
        m_canDbcPathEdit = new QLineEdit(dbcRow);
        m_canDbcPathEdit->setObjectName(QStringLiteral("canDbcPathEdit"));
        m_canDbcPathEdit->setPlaceholderText(QStringLiteral("可选 .dbc 数据库路径..."));
        m_canDbcBrowseBtn = new QPushButton(QStringLiteral("浏览"), dbcRow);
        m_canDbcBrowseBtn->setFixedWidth(44);
        connect(m_canDbcCheck, &QCheckBox::toggled, dbcRow, &QWidget::setVisible);
        connect(m_canDbcBrowseBtn, &QPushButton::clicked, this, [this]() {
            const QString cur = m_canDbcPathEdit ? m_canDbcPathEdit->text().trimmed() : QString();
            const QString chosen = QFileDialog::getOpenFileName(
                this, QStringLiteral("选择 Vector CAN DBC 数据库文件"), cur,
                QStringLiteral("CAN DBC 文件 (*.dbc);;所有文件 (*.*)"));
            if (!chosen.isEmpty() && m_canDbcPathEdit) {
                m_canDbcPathEdit->setText(QDir::toNativeSeparators(chosen));
                if (m_canDbcCheck && !m_canDbcCheck->isChecked())
                    m_canDbcCheck->setChecked(true);
                else
                    emitCanConfig();
            }
        });
        dbcLay->addWidget(m_canDbcPathEdit, 1);
        dbcLay->addWidget(m_canDbcBrowseBtn);

        m_canRadixCombo = makeRadixCombo(box);
        m_canShowBusCheck = new QCheckBox(QStringLiteral("叠加 CAN 总线条带"), box);
        m_canShowBusCheck->setChecked(true);
        m_canShowThreshCheck = new QCheckBox(QStringLiteral("显示判决阈值线"), box);

        form->addRow(QStringLiteral("输入方式"), m_canDiffCheck);
        form->addRow(QStringLiteral("CAN_H / RX"), m_canChACombo);
        form->addRow(QStringLiteral("CAN_L"), m_canChBCombo);
        form->addRow(QStringLiteral("波特率(bps)"), m_canBitrateCombo);
        form->addRow(QStringLiteral("采样率护栏"), m_canOversampleLabel);
        form->addRow(QStringLiteral("采样点"), m_canSamplePtSpin);
        form->addRow(QStringLiteral("判决阈值"), m_canThreshSpin);
        form->addRow(QStringLiteral("迟滞宽度"), m_canHystSpin);
        form->addRow(QStringLiteral("显性极性"), m_canInvertCheck);
        form->addRow(QStringLiteral("快速校准"), autoBtn);
        form->addRow(QStringLiteral("信号解析"), m_canDbcCheck);
        form->addRow(QString(), dbcRow);
        form->addRow(QStringLiteral("显示进制"), m_canRadixCombo);
        form->addRow(QStringLiteral("波形叠加"), m_canShowBusCheck);
        form->addRow(QStringLiteral("阈值参考"), m_canShowThreshCheck);
        lay->addWidget(box);

        connect(m_canDiffCheck, &QCheckBox::toggled, this, [this](bool diff) {
            if (m_canChBCombo) m_canChBCombo->setEnabled(diff);
            if (!m_updating) {
                const QSignalBlocker b1(m_canInvertCheck), b2(m_canThreshSpin);
                m_canInvertCheck->setChecked(diff);
                m_canThreshSpin->setValue(diff ? 0.90 : 1.50);
            }
            emitCanConfig();
        });
        for (auto *cb : {m_canChACombo, m_canChBCombo, m_canBitrateCombo, m_canRadixCombo})
            connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
                if (m_lastKnownSampleRate > 0.0)
                    setBusOversampleInfo(ProtocolBusKind::Can, m_lastKnownSampleRate);
                emitCanConfig();
            });
        connect(m_canBitrateCombo->lineEdit(), &QLineEdit::editingFinished, this, [this]() {
            if (m_lastKnownSampleRate > 0.0)
                setBusOversampleInfo(ProtocolBusKind::Can, m_lastKnownSampleRate);
            emitCanConfig();
        });
        for (auto *sp : {m_canSamplePtSpin, m_canThreshSpin, m_canHystSpin})
            connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() { emitCanConfig(); });
        for (auto *ck : {m_canInvertCheck, m_canDbcCheck, m_canShowBusCheck, m_canShowThreshCheck})
            connect(ck, &QCheckBox::toggled, this, [this]() { emitCanConfig(); });
        connect(m_canDbcPathEdit, &QLineEdit::editingFinished, this, [this]() { emitCanConfig(); });
    }
    m_cfgStack->addWidget(m_canConfigBody); // index 3: CAN

    // ---- ARINC 429 配置页 (m_cfgStack index 4) ----
    m_a429ConfigBody = new QWidget(m_cfgStack);
    {
        auto *lay = new QVBoxLayout(m_a429ConfigBody);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(6);
        auto *box = new QGroupBox(QStringLiteral("ARINC 429 双极性 RZ 参数"), m_a429ConfigBody);
        auto *form = new QFormLayout(box);
        form->setContentsMargins(8, 12, 8, 8);
        form->setSpacing(5);

        m_a429DiffCheck = new QCheckBox(QStringLiteral("差分输入 (A − B)"), box);
        m_a429DiffCheck->setChecked(true);
        m_a429ChACombo = new QComboBox(box);
        populateSerial32Channels(m_a429ChACombo);
        m_a429ChACombo->setCurrentIndex(0);
        m_a429ChBCombo = new QComboBox(box);
        populateSerial32Channels(m_a429ChBCombo);
        m_a429ChBCombo->setCurrentIndex(1);

        m_a429BitrateCombo = new QComboBox(box);
        m_a429BitrateCombo->setEditable(true);
        m_a429BitrateCombo->setValidator(new QIntValidator(1000, 1000000, m_a429BitrateCombo));
        m_a429BitrateCombo->addItem(QStringLiteral("100000"), 100000);
        m_a429BitrateCombo->addItem(QStringLiteral("12500"), 12500);
        m_a429BitrateCombo->setCurrentIndex(0);

        m_a429OversampleLabel = new QLabel(QStringLiteral("等待采样数据"), box);
        m_a429OversampleLabel->setWordWrap(true);
        m_a429OversampleLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));

        m_a429HighThreshSpin = createThresholdSpin(box, 3.0);
        m_a429LowThreshSpin  = createThresholdSpin(box, -3.0);
        m_a429HystSpin = new QDoubleSpinBox(box);
        m_a429HystSpin->setRange(0.0, 5.0);
        m_a429HystSpin->setDecimals(2);
        m_a429HystSpin->setSingleStep(0.1);
        m_a429HystSpin->setSuffix(QStringLiteral(" V"));
        m_a429HystSpin->setValue(0.5);

        m_a429ParityCombo = new QComboBox(box);
        m_a429ParityCombo->addItem(QStringLiteral("奇校验 (标准 Odd)"), true);
        m_a429ParityCombo->addItem(QStringLiteral("偶校验 (Even)"), false);

        auto *autoBtn = new QPushButton(QStringLiteral("自动高低阈值"), box);
        connect(autoBtn, &QPushButton::clicked, this, &ProtocolDockWidget::busAutoThresholdRequested);
        m_a429EngCheck = new QCheckBox(QStringLiteral("解析航电 BNR 工程物理量与 SSM"), box);
        m_a429EngCheck->setObjectName(QStringLiteral("a429EngCheck"));
        m_a429EngCheck->setChecked(true);
        m_a429RadixCombo = makeRadixCombo(box);
        m_a429ShowBusCheck = new QCheckBox(QStringLiteral("叠加 429 总线条带"), box);
        m_a429ShowBusCheck->setChecked(true);
        m_a429ShowThreshCheck = new QCheckBox(QStringLiteral("显示高低阈值线"), box);

        form->addRow(QStringLiteral("输入方式"), m_a429DiffCheck);
        form->addRow(QStringLiteral("通道 A(+)"), m_a429ChACombo);
        form->addRow(QStringLiteral("通道 B(−)"), m_a429ChBCombo);
        form->addRow(QStringLiteral("速率(bps)"), m_a429BitrateCombo);
        form->addRow(QStringLiteral("采样率护栏"), m_a429OversampleLabel);
        form->addRow(QStringLiteral("高阈值 (+1)"), m_a429HighThreshSpin);
        form->addRow(QStringLiteral("低阈值 (−1)"), m_a429LowThreshSpin);
        form->addRow(QStringLiteral("迟滞宽度"), m_a429HystSpin);
        form->addRow(QStringLiteral("奇偶校验"), m_a429ParityCombo);
        form->addRow(QStringLiteral("快速校准"), autoBtn);
        form->addRow(QStringLiteral("航电字典"), m_a429EngCheck);
        form->addRow(QStringLiteral("显示进制"), m_a429RadixCombo);
        form->addRow(QStringLiteral("波形叠加"), m_a429ShowBusCheck);
        form->addRow(QStringLiteral("阈值参考"), m_a429ShowThreshCheck);
        lay->addWidget(box);

        connect(m_a429DiffCheck, &QCheckBox::toggled, this, [this](bool diff) {
            if (m_a429ChBCombo) m_a429ChBCombo->setEnabled(diff);
            emitArinc429Config();
        });
        for (auto *cb : {m_a429ChACombo, m_a429ChBCombo, m_a429BitrateCombo, m_a429ParityCombo, m_a429RadixCombo})
            connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
                if (m_lastKnownSampleRate > 0.0)
                    setBusOversampleInfo(ProtocolBusKind::Arinc429, m_lastKnownSampleRate);
                emitArinc429Config();
            });
        connect(m_a429BitrateCombo->lineEdit(), &QLineEdit::editingFinished, this, [this]() {
            if (m_lastKnownSampleRate > 0.0)
                setBusOversampleInfo(ProtocolBusKind::Arinc429, m_lastKnownSampleRate);
            emitArinc429Config();
        });
        for (auto *sp : {m_a429HighThreshSpin, m_a429LowThreshSpin, m_a429HystSpin})
            connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() { emitArinc429Config(); });
        for (auto *ck : {m_a429EngCheck, m_a429ShowBusCheck, m_a429ShowThreshCheck})
            connect(ck, &QCheckBox::toggled, this, [this]() { emitArinc429Config(); });
    }
    m_cfgStack->addWidget(m_a429ConfigBody); // index 4: ARINC 429

    // ---- MIL-STD-1553B 配置页 (m_cfgStack index 5) ----
    m_m1553ConfigBody = new QWidget(m_cfgStack);
    {
        auto *lay = new QVBoxLayout(m_m1553ConfigBody);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(6);
        auto *box = new QGroupBox(QStringLiteral("MIL-STD-1553B 曼彻斯特 II 参数"), m_m1553ConfigBody);
        auto *form = new QFormLayout(box);
        form->setContentsMargins(8, 12, 8, 8);
        form->setSpacing(5);

        m_m1553DiffCheck = new QCheckBox(QStringLiteral("差分输入 (Bus+ − Bus−)"), box);
        m_m1553DiffCheck->setChecked(true);
        m_m1553ChACombo = new QComboBox(box);
        populateSerial32Channels(m_m1553ChACombo);
        m_m1553ChACombo->setCurrentIndex(0);
        m_m1553ChBCombo = new QComboBox(box);
        populateSerial32Channels(m_m1553ChBCombo);
        m_m1553ChBCombo->setCurrentIndex(1);

        m_m1553BitrateCombo = new QComboBox(box);
        m_m1553BitrateCombo->setEditable(true);
        m_m1553BitrateCombo->setValidator(new QIntValidator(100000, 10000000, m_m1553BitrateCombo));
        m_m1553BitrateCombo->addItem(QStringLiteral("1000000"), 1000000);
        m_m1553BitrateCombo->setCurrentIndex(0);

        m_m1553OversampleLabel = new QLabel(QStringLiteral("等待采样数据"), box);
        m_m1553OversampleLabel->setWordWrap(true);
        m_m1553OversampleLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));

        m_m1553HighThreshSpin = createThresholdSpin(box, 2.0);
        m_m1553LowThreshSpin  = createThresholdSpin(box, -2.0);
        m_m1553HystSpin = new QDoubleSpinBox(box);
        m_m1553HystSpin->setRange(0.0, 5.0);
        m_m1553HystSpin->setDecimals(2);
        m_m1553HystSpin->setSingleStep(0.1);
        m_m1553HystSpin->setSuffix(QStringLiteral(" V"));
        m_m1553HystSpin->setValue(0.3);

        auto *autoBtn = new QPushButton(QStringLiteral("自动高低阈值"), box);
        connect(autoBtn, &QPushButton::clicked, this, &ProtocolDockWidget::busAutoThresholdRequested);
        m_m1553TxRuleCheck = new QCheckBox(QStringLiteral("校验消息字数与 RT 响应时间 (4~12µs)"), box);
        m_m1553TxRuleCheck->setObjectName(QStringLiteral("m1553TxRuleCheck"));
        m_m1553TxRuleCheck->setChecked(true);
        m_m1553RadixCombo = makeRadixCombo(box);
        m_m1553ShowBusCheck = new QCheckBox(QStringLiteral("叠加 1553B 总线条带"), box);
        m_m1553ShowBusCheck->setChecked(true);
        m_m1553ShowThreshCheck = new QCheckBox(QStringLiteral("显示高低阈值线"), box);

        form->addRow(QStringLiteral("输入方式"), m_m1553DiffCheck);
        form->addRow(QStringLiteral("通道 Bus+"), m_m1553ChACombo);
        form->addRow(QStringLiteral("通道 Bus−"), m_m1553ChBCombo);
        form->addRow(QStringLiteral("速率(bps)"), m_m1553BitrateCombo);
        form->addRow(QStringLiteral("采样率护栏"), m_m1553OversampleLabel);
        form->addRow(QStringLiteral("高阈值 (+1)"), m_m1553HighThreshSpin);
        form->addRow(QStringLiteral("低阈值 (−1)"), m_m1553LowThreshSpin);
        form->addRow(QStringLiteral("迟滞宽度"), m_m1553HystSpin);
        form->addRow(QStringLiteral("快速校准"), autoBtn);
        form->addRow(QStringLiteral("事务审计"), m_m1553TxRuleCheck);
        form->addRow(QStringLiteral("显示进制"), m_m1553RadixCombo);
        form->addRow(QStringLiteral("波形叠加"), m_m1553ShowBusCheck);
        form->addRow(QStringLiteral("阈值参考"), m_m1553ShowThreshCheck);
        lay->addWidget(box);

        connect(m_m1553DiffCheck, &QCheckBox::toggled, this, [this](bool diff) {
            if (m_m1553ChBCombo) m_m1553ChBCombo->setEnabled(diff);
            emitMil1553Config();
        });
        for (auto *cb : {m_m1553ChACombo, m_m1553ChBCombo, m_m1553BitrateCombo, m_m1553RadixCombo})
            connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
                if (m_lastKnownSampleRate > 0.0)
                    setBusOversampleInfo(ProtocolBusKind::Mil1553, m_lastKnownSampleRate);
                emitMil1553Config();
            });
        connect(m_m1553BitrateCombo->lineEdit(), &QLineEdit::editingFinished, this, [this]() {
            if (m_lastKnownSampleRate > 0.0)
                setBusOversampleInfo(ProtocolBusKind::Mil1553, m_lastKnownSampleRate);
            emitMil1553Config();
        });
        for (auto *sp : {m_m1553HighThreshSpin, m_m1553LowThreshSpin, m_m1553HystSpin})
            connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() { emitMil1553Config(); });
        for (auto *ck : {m_m1553TxRuleCheck, m_m1553ShowBusCheck, m_m1553ShowThreshCheck})
            connect(ck, &QCheckBox::toggled, this, [this]() { emitMil1553Config(); });
    }
    m_cfgStack->addWidget(m_m1553ConfigBody); // index 5: MIL-STD-1553B

    // ---- 3. 录波全记录后台解码（串口与 SPI 共用） ----
    auto *replayBox = new QGroupBox(QStringLiteral("录波全记录解码"), cfgPage);
    m_serReplayBox = replayBox;
    auto *repLay = new QVBoxLayout(replayBox);
    repLay->setContentsMargins(8, 12, 8, 8);
    repLay->setSpacing(6);
    auto *repBtnRow = new QHBoxLayout();
    repBtnRow->setSpacing(4);
    m_serFullDecodeBtn = new QPushButton(QStringLiteral("全记录后台解码"), replayBox);
    m_serFullDecodeBtn->setObjectName(QStringLiteral("serFullDecodeBtn"));
    m_serFullDecodeBtn->setToolTip(QStringLiteral("优先秒开复用历史 .wddec 解析缓存；未命中时高速多线程解码并自动保存缓存"));
    m_serForceReparseBtn = new QPushButton(QStringLiteral("重解"), replayBox);
    m_serForceReparseBtn->setObjectName(QStringLiteral("serForceReparseBtn"));
    m_serForceReparseBtn->setFixedWidth(44);
    m_serForceReparseBtn->setToolTip(QStringLiteral("忽略已有 .wddec 历史缓存，重新扫描整段录波并覆盖刷新缓存"));
    m_serCancelFullBtn = new QPushButton(QStringLiteral("取消"), replayBox);
    m_serCancelFullBtn->setEnabled(false);
    m_serCancelFullBtn->setVisible(false);
    connect(m_serFullDecodeBtn, &QPushButton::clicked, this, &ProtocolDockWidget::serialFullRecordDecodeRequested);
    connect(m_serForceReparseBtn, &QPushButton::clicked, this, &ProtocolDockWidget::serialFullRecordForceReparseRequested);
    connect(m_serCancelFullBtn, &QPushButton::clicked, this, &ProtocolDockWidget::serialFullRecordCancelRequested);
    repBtnRow->addWidget(m_serFullDecodeBtn, 1);
    repBtnRow->addWidget(m_serForceReparseBtn);
    repBtnRow->addWidget(m_serCancelFullBtn);
    repLay->addLayout(repBtnRow);

    m_serExportBtn = new QPushButton(QStringLiteral("导出解码结果 (CSV / 仅错误 / 报告)..."), replayBox);
    m_serExportBtn->setObjectName(QStringLiteral("serDockExportBtn"));
    m_serExportBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#C4D3E3; border:1px solid #35475E;"
        " border-radius:2px; padding:3px 6px; font-size:11px; }"
        "QPushButton:hover { border-color:#39A5C8; color:#EAF6FC; }"));
    connect(m_serExportBtn, &QPushButton::clicked, this, [this]() {
        emit exportResultsRequested(m_serExportBtn);
    });
    repLay->addWidget(m_serExportBtn);

    m_serFullProgress = new QProgressBar(replayBox);
    m_serFullProgress->setRange(0, 100);
    m_serFullProgress->setValue(0);
    m_serFullProgress->setFixedHeight(10);
    m_serFullProgress->setTextVisible(false);
    m_serFullProgress->setVisible(false);
    repLay->addWidget(m_serFullProgress);

    m_serFullStatus = new QLabel(QStringLiteral("已解析过的记录打开时将自动秒开复用；参数改动后可全段解码或重解"), replayBox);
    m_serFullStatus->setWordWrap(true);
    m_serFullStatus->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
    repLay->addWidget(m_serFullStatus);
    m_serReplayBox->setVisible(false);
    cfgRoot->addWidget(replayBox);

    // ---- 4. 示波模式异常监控抓捕（7x24h 零连续落盘，命中异常自动截取前后片段） ----
    auto *monBox = new QGroupBox(QStringLiteral("示波异常监控抓捕"), cfgPage);
    m_liveMonitorBox = monBox;
    auto *monLay = new QVBoxLayout(monBox);
    monLay->setContentsMargins(8, 12, 8, 8);
    monLay->setSpacing(5);

    auto *monTopRow = new QHBoxLayout();
    monTopRow->setSpacing(4);
    m_monToggleBtn = new QPushButton(QStringLiteral("开始异常监控"), monBox);
    m_monToggleBtn->setObjectName(QStringLiteral("protocolMonToggleBtn"));
    m_monToggleBtn->setCheckable(true);
    m_monToggleBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#133248; color:#E0F4FF; border:1px solid #38BDF8;"
        " border-radius:3px; padding:4px 8px; font-size:11px; font-weight:bold; }"
        "QPushButton:hover { background:#1A4563; }"
        "QPushButton:checked { background:#4E1D24; border-color:#F05454; color:#FFD7DA; }"));
    connect(m_monToggleBtn, &QPushButton::clicked, this, [this](bool checked) {
        saveMonitorSettings();
        // 交由主控决定实际启停（避免启动失败时按钮状态错位）
        const QSignalBlocker b(m_monToggleBtn);
        m_monToggleBtn->setChecked(m_monRunning);
        emit monitorToggleRequested(checked);
    });
    m_monSimBtn = new QPushButton(QStringLiteral("模拟测试"), monBox);
    m_monSimBtn->setObjectName(QStringLiteral("protocolMonSimBtn"));
    m_monSimBtn->setFixedWidth(68);
    m_monSimBtn->setToolTip(QStringLiteral("无下位机时一键注入含协议错误的模拟波形，自动触发截取落盘并验证回放"));
    m_monSimBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#9FD9EE; border:1px solid #35475E;"
        " border-radius:3px; padding:4px 6px; font-size:11px; }"
        "QPushButton:hover { border-color:#38BDF8; color:#EAF6FC; }"));
    connect(m_monSimBtn, &QPushButton::clicked, this, [this]() {
        saveMonitorSettings();
        emit monitorSimulateErrorRequested();
    });
    monTopRow->addWidget(m_monToggleBtn, 1);
    monTopRow->addWidget(m_monSimBtn);
    monLay->addLayout(monTopRow);

    auto *monGrid = new QGridLayout();
    monGrid->setContentsMargins(0, 0, 0, 0);
    monGrid->setHorizontalSpacing(4);
    monGrid->setVerticalSpacing(4);

    m_monPreSpin = new QDoubleSpinBox(monBox);
    m_monPreSpin->setRange(0.5, 2000.0);
    m_monPreSpin->setDecimals(1);
    m_monPreSpin->setSuffix(QStringLiteral(" ms"));
    m_monPreSpin->setValue(10.0);

    m_monPostSpin = new QDoubleSpinBox(monBox);
    m_monPostSpin->setRange(0.5, 2000.0);
    m_monPostSpin->setDecimals(1);
    m_monPostSpin->setSuffix(QStringLiteral(" ms"));
    m_monPostSpin->setValue(20.0);

    m_monCooldownSpin = new QDoubleSpinBox(monBox);
    m_monCooldownSpin->setRange(50.0, 60000.0);
    m_monCooldownSpin->setDecimals(0);
    m_monCooldownSpin->setSingleStep(100.0);
    m_monCooldownSpin->setSuffix(QStringLiteral(" ms"));
    m_monCooldownSpin->setValue(500.0);

    m_monMaxEventsSpin = new QSpinBox(monBox);
    m_monMaxEventsSpin->setRange(1, 5000);
    m_monMaxEventsSpin->setSuffix(QStringLiteral(" 段"));
    m_monMaxEventsSpin->setValue(200);

    monGrid->addWidget(new QLabel(QStringLiteral("异常前"), monBox), 0, 0);
    monGrid->addWidget(m_monPreSpin, 0, 1);
    monGrid->addWidget(new QLabel(QStringLiteral("异常后"), monBox), 0, 2);
    monGrid->addWidget(m_monPostSpin, 0, 3);
    monGrid->addWidget(new QLabel(QStringLiteral("冷却期"), monBox), 1, 0);
    monGrid->addWidget(m_monCooldownSpin, 1, 1);
    monGrid->addWidget(new QLabel(QStringLiteral("最多存"), monBox), 1, 2);
    monGrid->addWidget(m_monMaxEventsSpin, 1, 3);
    monLay->addLayout(monGrid);

    m_monSerialFilterWrap = new QWidget(monBox);
    auto *serFltLay = new QHBoxLayout(m_monSerialFilterWrap);
    serFltLay->setContentsMargins(0, 0, 0, 0);
    serFltLay->setSpacing(6);
    m_monParityCheck = new QCheckBox(QStringLiteral("校验错"), m_monSerialFilterWrap);
    m_monParityCheck->setChecked(true);
    m_monFramingCheck = new QCheckBox(QStringLiteral("帧格式错"), m_monSerialFilterWrap);
    m_monFramingCheck->setChecked(true);
    m_monBreakCheck = new QCheckBox(QStringLiteral("BREAK"), m_monSerialFilterWrap);
    m_monBreakCheck->setChecked(true);
    serFltLay->addWidget(m_monParityCheck);
    serFltLay->addWidget(m_monFramingCheck);
    serFltLay->addWidget(m_monBreakCheck);
    serFltLay->addStretch(1);
    monLay->addWidget(m_monSerialFilterWrap);

    m_monSpiFilterWrap = new QWidget(monBox);
    auto *spiFltLay = new QHBoxLayout(m_monSpiFilterWrap);
    spiFltLay->setContentsMargins(0, 0, 0, 0);
    spiFltLay->setSpacing(8);
    m_monIncompleteCheck = new QCheckBox(QStringLiteral("残缺字"), m_monSpiFilterWrap);
    m_monIncompleteCheck->setChecked(true);
    m_monGlitchCheck = new QCheckBox(QStringLiteral("时钟毛刺"), m_monSpiFilterWrap);
    m_monGlitchCheck->setChecked(true);
    spiFltLay->addWidget(m_monIncompleteCheck);
    spiFltLay->addWidget(m_monGlitchCheck);
    spiFltLay->addStretch(1);
    m_monSpiFilterWrap->setVisible(false);
    monLay->addWidget(m_monSpiFilterWrap);

    m_monGenericFilterWrap = new QWidget(monBox);
    auto *genFltLay = new QHBoxLayout(m_monGenericFilterWrap);
    genFltLay->setContentsMargins(0, 0, 0, 0);
    genFltLay->setSpacing(6);
    m_monGenericErrCheck = new QCheckBox(QStringLiteral("协议错误帧 (NACK/CRC/奇偶/曼彻斯特/RT超时)"), m_monGenericFilterWrap);
    m_monGenericErrCheck->setChecked(true);
    genFltLay->addWidget(m_monGenericErrCheck);
    genFltLay->addStretch(1);
    m_monGenericFilterWrap->setVisible(false);
    monLay->addWidget(m_monGenericFilterWrap);

    auto *patRow = new QHBoxLayout();
    patRow->setSpacing(4);
    m_monHexEdit = new QLineEdit(monBox);
    m_monHexEdit->setPlaceholderText(QStringLiteral("特征 HEX (可选 如 EE 或 AA 55)"));
    m_monHexEdit->setStyleSheet(QStringLiteral(
        "QLineEdit { background:#0D131D; color:#DCE7F3; border:1px solid #35475E;"
        " border-radius:2px; padding:1px 5px; font-size:11px; min-height:20px; }"));
    m_monSaveAllChCheck = new QCheckBox(QStringLiteral("全通道"), monBox);
    m_monSaveAllChCheck->setChecked(true);
    m_monSaveAllChCheck->setToolTip(QStringLiteral("勾选时保存全部已使能通道波形；取消则仅保存协议关联通道以节省磁盘"));
    patRow->addWidget(m_monHexEdit, 1);
    patRow->addWidget(m_monSaveAllChCheck);
    monLay->addLayout(patRow);

    m_monStopOnHitCheck = new QCheckBox(QStringLiteral("命中即停 (实时示波软触发定格)"), monBox);
    m_monStopOnHitCheck->setObjectName(QStringLiteral("protocolMonStopOnHitCheck"));
    m_monStopOnHitCheck->setToolTip(QStringLiteral(
        "勾选后：实时示波运行期间一旦命中上方协议错误或目标 ID/HEX 特征，立即自动停止示波采集并聚焦到命中帧"));
    connect(m_monStopOnHitCheck, &QCheckBox::toggled, this, [this]() { saveMonitorSettings(); });
    monLay->addWidget(m_monStopOnHitCheck);

    auto *dirRow = new QHBoxLayout();
    dirRow->setSpacing(3);
    m_monDirEdit = new QLineEdit(monBox);
    m_monDirEdit->setReadOnly(true);
    m_monDirEdit->setStyleSheet(QStringLiteral(
        "QLineEdit { background:#0B111A; color:#9EB2C7; border:1px solid #26374D;"
        " border-radius:2px; padding:1px 4px; font-size:10px; min-height:20px; }"));
    m_monBrowseDirBtn = new QPushButton(QStringLiteral("目录"), monBox);
    m_monBrowseDirBtn->setFixedWidth(40);
    m_monBrowseDirBtn->setStyleSheet(QStringLiteral("padding:2px 4px; font-size:11px;"));
    m_monOpenDirBtn = new QPushButton(QStringLiteral("打开"), monBox);
    m_monOpenDirBtn->setFixedWidth(40);
    m_monOpenDirBtn->setStyleSheet(QStringLiteral("padding:2px 4px; font-size:11px;"));
    connect(m_monBrowseDirBtn, &QPushButton::clicked, this, [this]() {
        const QString cur = m_monDirEdit ? m_monDirEdit->text().trimmed() : QString();
        const QString chosen = QFileDialog::getExistingDirectory(
            this, QStringLiteral("选择异常抓捕波形保存目录"),
            cur.isEmpty() ? ProtocolErrorMonitorConfig::defaultSaveRootDir() : cur);
        if (!chosen.isEmpty() && m_monDirEdit) {
            m_monDirEdit->setText(QDir::toNativeSeparators(chosen));
            saveMonitorSettings();
        }
    });
    connect(m_monOpenDirBtn, &QPushButton::clicked, this, [this]() {
        const QString p = m_monDirEdit ? m_monDirEdit->text().trimmed() : QString();
        if (!p.isEmpty()) {
            QDir().mkpath(p);
            QDesktopServices::openUrl(QUrl::fromLocalFile(p));
        }
    });
    dirRow->addWidget(m_monDirEdit, 1);
    dirRow->addWidget(m_monBrowseDirBtn);
    dirRow->addWidget(m_monOpenDirBtn);
    monLay->addLayout(dirRow);

    m_monStatsLabel = new QLabel(QStringLiteral("未启动（正常波形零落盘，命中异常自动截取前后片段）"), monBox);
    m_monStatsLabel->setWordWrap(true);
    m_monStatsLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
    monLay->addWidget(m_monStatsLabel);

    m_monEventList = new QListWidget(monBox);
    m_monEventList->setObjectName(QStringLiteral("protocolMonEventList"));
    m_monEventList->setMaximumHeight(112);
    m_monEventList->setStyleSheet(QStringLiteral(
        "QListWidget { background:#0B111A; color:#DCE7F3; border:1px solid #26374D;"
        " font-family:\"Consolas\",\"Microsoft YaHei\"; font-size:11px; }"
        "QListWidget::item { padding:2px 4px; }"
        "QListWidget::item:selected { background:#1B455F; color:#EAF6FC; }"));
    connect(m_monEventList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        if (!item) return;
        const QString dir = item->data(Qt::UserRole).toString();
        const auto bus = static_cast<ProtocolBusKind>(item->data(Qt::UserRole + 1).toInt());
        if (!dir.isEmpty()) emit monitorReplayEventRequested(dir, bus);
    });
    connect(m_monEventList, &QListWidget::currentRowChanged, this, [this](int row) {
        if (m_monReplayBtn) m_monReplayBtn->setEnabled(row >= 0);
    });
    monLay->addWidget(m_monEventList);

    auto *monActRow = new QHBoxLayout();
    monActRow->setSpacing(4);
    m_monReplayBtn = new QPushButton(QStringLiteral("回放选中"), monBox);
    m_monReplayBtn->setEnabled(false);
    m_monReplayBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background:#182230; color:#79DBFF; border:1px solid #35475E;"
        " border-radius:2px; padding:2px 6px; font-size:11px; }"
        "QPushButton:hover:enabled { border-color:#38BDF8; }"
        "QPushButton:disabled { color:#5E6D80; border-color:#232F3F; }"));
    connect(m_monReplayBtn, &QPushButton::clicked, this, [this]() {
        if (!m_monEventList) return;
        if (QListWidgetItem *item = m_monEventList->currentItem()) {
            const QString dir = item->data(Qt::UserRole).toString();
            const auto bus = static_cast<ProtocolBusKind>(item->data(Qt::UserRole + 1).toInt());
            if (!dir.isEmpty()) emit monitorReplayEventRequested(dir, bus);
        }
    });
    m_monExportBtn = new QPushButton(QStringLiteral("导出总表"), monBox);
    m_monExportBtn->setStyleSheet(QStringLiteral("padding:2px 6px; font-size:11px;"));
    connect(m_monExportBtn, &QPushButton::clicked, this, &ProtocolDockWidget::monitorExportLogRequested);
    m_monClearBtn = new QPushButton(QStringLiteral("清空"), monBox);
    m_monClearBtn->setFixedWidth(44);
    m_monClearBtn->setStyleSheet(QStringLiteral("padding:2px 4px; font-size:11px;"));
    connect(m_monClearBtn, &QPushButton::clicked, this, &ProtocolDockWidget::monitorClearEventsRequested);
    monActRow->addWidget(m_monReplayBtn, 1);
    monActRow->addWidget(m_monExportBtn);
    monActRow->addWidget(m_monClearBtn);
    monLay->addLayout(monActRow);

    cfgRoot->addWidget(monBox);
    cfgRoot->addStretch(1);
    m_configScroll->setWidget(cfgPage);

    m_tableStack = new QStackedWidget(m_splitter);
    if (m_liveTable) m_tableStack->addWidget(m_liveTable);
    if (m_replayTable) m_tableStack->addWidget(m_replayTable);

    m_splitter->addWidget(m_configScroll);
    m_splitter->addWidget(m_tableStack);
    m_splitter->setStretchFactor(0, 0);
    m_splitter->setStretchFactor(1, 1);
    m_splitter->setSizes({306, 700});
    root->addWidget(m_splitter, 1);

    loadMonitorSettings();
    updateSerialFieldVisibility();
    updateSpiFieldVisibility();
    updateCfgStackHeight();
    updateMonitorVisibility();
    updateSummaryLabel();
}

void ProtocolDockWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    updateSplitterOrientation();
}

void ProtocolDockWidget::updateSplitterOrientation()
{
    if (!m_splitter || !m_configScroll) return;
    const bool horiz = (width() >= 580 && width() > height() * 11 / 10);
    const Qt::Orientation target = horiz ? Qt::Horizontal : Qt::Vertical;
    if (m_splitter->orientation() != target) {
        m_splitter->setOrientation(target);
        if (horiz) {
            m_configScroll->setMinimumWidth(272);
            m_configScroll->setMaximumWidth(356);
            m_configScroll->setMinimumHeight(0);
            m_configScroll->setMaximumHeight(QWIDGETSIZE_MAX);
            m_splitter->setSizes({306, qMax(260, width() - 310)});
        } else {
            m_configScroll->setMinimumWidth(0);
            m_configScroll->setMaximumWidth(QWIDGETSIZE_MAX);
            m_configScroll->setMinimumHeight(120);
            m_configScroll->setMaximumHeight(QWIDGETSIZE_MAX);
            const int cfgH = qBound(150, height() * 44 / 100, 290);
            m_splitter->setSizes({cfgH, qMax(140, height() - cfgH - 12)});
        }
    }
}

void ProtocolDockWidget::setReservedBus(const QString &name)
{
    m_reservedPage->setText(name.isEmpty() ? QString() : QStringLiteral("%1 解码尚未实现").arg(name));
    m_busStack->setCurrentIndex(name.isEmpty() ? 0 : 1);
}

void ProtocolDockWidget::setActiveBus(ProtocolBusKind bus)
{
    m_activeBus = bus;
    if (m_busStack)
        m_busStack->setCurrentIndex(0);
    if (m_cfgStack) {
        const int idx = qBound(0, int(bus), m_cfgStack->count() - 1);
        m_cfgStack->setCurrentIndex(idx);
        updateCfgStackHeight();
    }
    if (m_liveTable)
        m_liveTable->setActiveBusMode(bus);
    if (m_replayTable)
        m_replayTable->setActiveBusMode(bus);
    if (m_serReplayBox)
        m_serReplayBox->setVisible(m_recordReplay);
    if (m_lastKnownSampleRate > 0.0 && isGenericBusKind(bus))
        setBusOversampleInfo(bus, m_lastKnownSampleRate);
    updateMonitorVisibility();
    updateSummaryLabel();
}

void ProtocolDockWidget::updateCfgStackHeight()
{
    if (!m_cfgStack) return;
    const int cur = m_cfgStack->currentIndex();
    for (int i = 0; i < m_cfgStack->count(); ++i) {
        if (QWidget *w = m_cfgStack->widget(i)) {
            w->setSizePolicy(QSizePolicy::Preferred,
                             i == cur ? QSizePolicy::Preferred : QSizePolicy::Ignored);
        }
    }
    m_cfgStack->updateGeometry();
}

void ProtocolDockWidget::setLiveMode(bool live)
{
    m_liveMode = live;
    if (m_tableStack) {
        ProtocolPanel *target = live ? m_liveTable : m_replayTable;
        if (target && m_tableStack->indexOf(target) >= 0)
            m_tableStack->setCurrentWidget(target);
    }
    updateMonitorVisibility();
}

void ProtocolDockWidget::setRecordReplayMode(bool recordReplay)
{
    m_recordReplay = recordReplay;
    if (m_serReplayBox)
        m_serReplayBox->setVisible(recordReplay);
    updateMonitorVisibility();
}

void ProtocolDockWidget::updateMonitorVisibility()
{
    const bool genericBus = isGenericBusKind(m_activeBus);
    if (m_liveMonitorBox)
        m_liveMonitorBox->setVisible(m_liveMode && !m_recordReplay);
    const bool isSpi = (m_activeBus == ProtocolBusKind::Spi);
    if (m_monSerialFilterWrap) m_monSerialFilterWrap->setVisible(!isSpi && !genericBus);
    if (m_monSpiFilterWrap) m_monSpiFilterWrap->setVisible(isSpi);
    if (m_monGenericFilterWrap) m_monGenericFilterWrap->setVisible(genericBus);
    if (m_monHexEdit) {
        m_monHexEdit->setPlaceholderText(genericBus
            ? QStringLiteral("目标 ID/字节 HEX (可选 如 123 或 50 A5)")
            : QStringLiteral("特征 HEX (可选 如 EE 或 AA 55)"));
    }
}

void ProtocolDockWidget::loadMonitorSettings()
{
    QSettings s;
    s.beginGroup(QStringLiteral("ProtocolErrorMonitor"));
    const QString savedDir = s.value(QStringLiteral("saveRootDir")).toString().trimmed();
    if (m_monDirEdit) {
        m_monDirEdit->setText(QDir::toNativeSeparators(
            savedDir.isEmpty() ? ProtocolErrorMonitorConfig::defaultSaveRootDir() : savedDir));
    }
    if (m_monPreSpin) m_monPreSpin->setValue(s.value(QStringLiteral("preMs"), 10.0).toDouble());
    if (m_monPostSpin) m_monPostSpin->setValue(s.value(QStringLiteral("postMs"), 20.0).toDouble());
    if (m_monCooldownSpin) m_monCooldownSpin->setValue(s.value(QStringLiteral("cooldownMs"), 500.0).toDouble());
    if (m_monMaxEventsSpin) m_monMaxEventsSpin->setValue(s.value(QStringLiteral("maxEvents"), 200).toInt());
    if (m_monSaveAllChCheck) m_monSaveAllChCheck->setChecked(s.value(QStringLiteral("saveAllCh"), true).toBool());
    if (m_monStopOnHitCheck) m_monStopOnHitCheck->setChecked(s.value(QStringLiteral("stopOnHit"), false).toBool());
    if (m_monHexEdit) m_monHexEdit->setText(s.value(QStringLiteral("matchHex")).toString());
    s.endGroup();
}

void ProtocolDockWidget::saveMonitorSettings() const
{
    QSettings s;
    s.beginGroup(QStringLiteral("ProtocolErrorMonitor"));
    if (m_monDirEdit) s.setValue(QStringLiteral("saveRootDir"), QDir::fromNativeSeparators(m_monDirEdit->text().trimmed()));
    if (m_monPreSpin) s.setValue(QStringLiteral("preMs"), m_monPreSpin->value());
    if (m_monPostSpin) s.setValue(QStringLiteral("postMs"), m_monPostSpin->value());
    if (m_monCooldownSpin) s.setValue(QStringLiteral("cooldownMs"), m_monCooldownSpin->value());
    if (m_monMaxEventsSpin) s.setValue(QStringLiteral("maxEvents"), m_monMaxEventsSpin->value());
    if (m_monSaveAllChCheck) s.setValue(QStringLiteral("saveAllCh"), m_monSaveAllChCheck->isChecked());
    if (m_monStopOnHitCheck) s.setValue(QStringLiteral("stopOnHit"), m_monStopOnHitCheck->isChecked());
    if (m_monHexEdit) s.setValue(QStringLiteral("matchHex"), m_monHexEdit->text().trimmed());
    s.endGroup();
}

ProtocolErrorMonitorConfig ProtocolDockWidget::monitorConfig() const
{
    ProtocolErrorMonitorConfig cfg;
    cfg.saveRootDir = m_monDirEdit ? QDir::fromNativeSeparators(m_monDirEdit->text().trimmed()) : QString();
    if (cfg.saveRootDir.isEmpty()) cfg.saveRootDir = ProtocolErrorMonitorConfig::defaultSaveRootDir();
    cfg.preTriggerMs = m_monPreSpin ? m_monPreSpin->value() : 10.0;
    cfg.postTriggerMs = m_monPostSpin ? m_monPostSpin->value() : 20.0;
    cfg.cooldownMs = m_monCooldownSpin ? m_monCooldownSpin->value() : 500.0;
    cfg.maxSavedEvents = m_monMaxEventsSpin ? m_monMaxEventsSpin->value() : 200;
    cfg.catchParityErr = !m_monParityCheck || m_monParityCheck->isChecked();
    cfg.catchFramingErr = !m_monFramingCheck || m_monFramingCheck->isChecked();
    cfg.catchBreak = !m_monBreakCheck || m_monBreakCheck->isChecked();
    cfg.catchIncompleteWord = !m_monIncompleteCheck || m_monIncompleteCheck->isChecked();
    cfg.catchClkGlitch = !m_monGlitchCheck || m_monGlitchCheck->isChecked();
    cfg.catchGenericBusErr = !m_monGenericErrCheck || m_monGenericErrCheck->isChecked();
    cfg.stopAcquisitionOnHit = m_monStopOnHitCheck && m_monStopOnHitCheck->isChecked();
    cfg.matchHexPattern = m_monHexEdit ? m_monHexEdit->text().trimmed() : QString();
    cfg.saveAllEnabledChannels = !m_monSaveAllChCheck || m_monSaveAllChCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::setMonitorRunning(bool running)
{
    m_monRunning = running;
    if (m_monToggleBtn) {
        const QSignalBlocker b(m_monToggleBtn);
        m_monToggleBtn->setChecked(running);
        m_monToggleBtn->setText(running ? QStringLiteral("停止异常监控") : QStringLiteral("开始异常监控"));
    }
    const bool editable = !running;
    for (QWidget *w : {static_cast<QWidget *>(m_monPreSpin), static_cast<QWidget *>(m_monPostSpin),
                       static_cast<QWidget *>(m_monCooldownSpin), static_cast<QWidget *>(m_monMaxEventsSpin),
                       static_cast<QWidget *>(m_monParityCheck), static_cast<QWidget *>(m_monFramingCheck),
                       static_cast<QWidget *>(m_monBreakCheck), static_cast<QWidget *>(m_monIncompleteCheck),
                       static_cast<QWidget *>(m_monGlitchCheck), static_cast<QWidget *>(m_monGenericErrCheck),
                       static_cast<QWidget *>(m_monHexEdit), static_cast<QWidget *>(m_monSaveAllChCheck),
                       static_cast<QWidget *>(m_monBrowseDirBtn)}) {
        if (w) w->setEnabled(editable);
    }
}

void ProtocolDockWidget::updateMonitorStats(const ProtocolErrorMonitorStats &stats)
{
    if (!m_monStatsLabel) return;
    m_monStatsLabel->setText(stats.statusText);
    const char *color = stats.quotaReached ? "#F0AD4E"
        : (stats.running ? (stats.savedEvents > 0 ? "#FF9E8A" : "#65C69F") : "#8EA2B8");
    m_monStatsLabel->setStyleSheet(QStringLiteral("color:%1; font-size:11px;").arg(QLatin1String(color)));
}

void ProtocolDockWidget::appendMonitorEvent(const ProtocolErrorEvent &event)
{
    if (!m_monEventList) return;
    const QString label = QStringLiteral("#%1 [%2] %3")
        .arg(event.eventIndex)
        .arg(event.wallTime.toString(QStringLiteral("HH:mm:ss.zzz")))
        .arg(event.summary);
    auto *item = new QListWidgetItem(label);
    item->setData(Qt::UserRole, event.recordDir);
    item->setData(Qt::UserRole + 1, int(event.busKind));
    item->setToolTip(QStringLiteral("记录 ID: %1\n类型: %2\n点数: %3 (%4 MB)\n目录: %5\n双击或点击“回放选中”即可加载波形并自动对齐 T=0")
        .arg(event.recordId)
        .arg(event.errorType)
        .arg(event.savedPoints)
        .arg(double(event.diskBytes) / (1024.0 * 1024.0), 0, 'f', 2)
        .arg(QDir::toNativeSeparators(event.recordDir)));
    m_monEventList->insertItem(0, item);
    m_monEventList->setCurrentRow(0);
    if (m_monReplayBtn) m_monReplayBtn->setEnabled(true);
}

void ProtocolDockWidget::clearMonitorEvents()
{
    if (m_monEventList) m_monEventList->clear();
    if (m_monReplayBtn) m_monReplayBtn->setEnabled(false);
}

void ProtocolDockWidget::setConfigVisible(bool visible)
{
    if (m_configScroll)
        m_configScroll->setVisible(visible);
    if (m_toggleCfgBtn) {
        const QSignalBlocker b(m_toggleCfgBtn);
        m_toggleCfgBtn->setChecked(visible);
        m_toggleCfgBtn->setText(visible ? QStringLiteral("配置参数 ◀") : QStringLiteral("配置参数 ▶"));
    }
}

void ProtocolDockWidget::updateSerialFieldVisibility()
{
    const SerialProtocol proto = static_cast<SerialProtocol>(qBound(0, m_serProtoIndex, 3));
    const bool diff = m_serDiffBtns[1] && m_serDiffBtns[1]->isChecked();
    const bool is422 = (proto == SerialProtocol::Rs422);
    const bool rxOn = is422 && m_serRxEnableCheck && m_serRxEnableCheck->isChecked();

    if (m_serConfigBody) {
        if (auto *chALbl = m_serConfigBody->findChild<QLabel *>(QStringLiteral("serChALabel"))) {
            if (is422) chALbl->setText(diff ? QStringLiteral("TX+(A) 通道") : QStringLiteral("TX 通道"));
            else if (proto == SerialProtocol::Rs485) chALbl->setText(diff ? QStringLiteral("A(+) 通道") : QStringLiteral("总线通道"));
            else chALbl->setText(diff ? QStringLiteral("信号 A(+) 通道") : QStringLiteral("信号通道"));
        }
    }
    if (auto *chBLbl = qobject_cast<QLabel *>(m_serChBLabel)) {
        chBLbl->setText(is422 ? QStringLiteral("TX−(B) 通道") : QStringLiteral("B(−) 通道"));
    }

    if (m_serChBLabel) m_serChBLabel->setVisible(diff);
    if (m_serChBWrap) m_serChBWrap->setVisible(diff);

    if (auto *rxBox = m_serConfigBody ? m_serConfigBody->findChild<QWidget *>(QStringLiteral("serRxContainer")) : nullptr)
        rxBox->setVisible(is422);
    if (m_serRxCheckLabel) m_serRxCheckLabel->setVisible(is422);
    if (m_serRxEnableCheck) m_serRxEnableCheck->setVisible(is422);
    if (m_serRxChALabel) {
        if (auto *rxALbl = qobject_cast<QLabel *>(m_serRxChALabel))
            rxALbl->setText(diff ? QStringLiteral("RX+(A) 通道") : QStringLiteral("RX 通道"));
        m_serRxChALabel->setVisible(rxOn);
    }
    if (m_serRxChAWrap) m_serRxChAWrap->setVisible(rxOn);
    if (m_serRxChBLabel) m_serRxChBLabel->setVisible(rxOn && diff);
    if (m_serRxChBWrap) m_serRxChBWrap->setVisible(rxOn && diff);

    if (m_serShowDiffCheck)
        m_serShowDiffCheck->setVisible(diff);
}

void ProtocolDockWidget::updateSpiFieldVisibility()
{
    const int mosiCh = m_spiMosiCombo ? m_spiMosiCombo->currentData().toInt() : -1;
    const int misoCh = m_spiMisoCombo ? m_spiMisoCombo->currentData().toInt() : -1;
    const int csCh = m_spiCsCombo ? m_spiCsCombo->currentData().toInt() : -1;
    const bool hasCs = (csCh >= 0);
    const bool perCh = m_spiPerChCheck && m_spiPerChCheck->isChecked();

    if (m_spiCsPolLabel) m_spiCsPolLabel->setVisible(hasCs);
    if (m_spiCsPolCombo) m_spiCsPolCombo->setVisible(hasCs);
    if (m_spiIdleTimeoutLabel) m_spiIdleTimeoutLabel->setVisible(!hasCs);
    if (m_spiIdleTimeoutSpin) m_spiIdleTimeoutSpin->setVisible(!hasCs);

    if (m_spiThreshSpin) m_spiThreshSpin->setVisible(!perCh);
    if (m_spiPerChHintLabel) m_spiPerChHintLabel->setVisible(perCh);
    if (m_spiPerChWrap) m_spiPerChWrap->setVisible(perCh);

    if (m_spiSclkThreshSpin) m_spiSclkThreshSpin->setEnabled(true);
    if (m_spiMosiThreshSpin) m_spiMosiThreshSpin->setEnabled(mosiCh >= 0);
    if (m_spiMisoThreshSpin) m_spiMisoThreshSpin->setEnabled(misoCh >= 0);
    if (m_spiCsThreshSpin) m_spiCsThreshSpin->setEnabled(hasCs);
}

void ProtocolDockWidget::updateSummaryLabel()
{
    if (!m_summaryLabel) return;
    if (m_activeBus == ProtocolBusKind::I2c) {
        const auto cfg = i2cConfig();
        m_summaryLabel->setText(QStringLiteral("I²C · SCL=CH%1 (%2V) · SDA=CH%3 (%4V)")
            .arg(cfg.sclCh).arg(cfg.sclThreshV, 0, 'f', 2)
            .arg(cfg.sdaCh).arg(cfg.sdaThreshV, 0, 'f', 2));
        return;
    }
    if (m_activeBus == ProtocolBusKind::Can) {
        const auto cfg = canConfig();
        m_summaryLabel->setText(QStringLiteral("CAN · %1 · %2 kbps · 采样点 %3%")
            .arg(cfg.differential ? QStringLiteral("CH%1−CH%2").arg(cfg.chA).arg(cfg.chB)
                                  : QStringLiteral("CH%1").arg(cfg.chA))
            .arg(cfg.bitrate / 1000.0, 0, 'f', 0)
            .arg(cfg.samplePointPct, 0, 'f', 0));
        return;
    }
    if (m_activeBus == ProtocolBusKind::Arinc429) {
        const auto cfg = arinc429Config();
        m_summaryLabel->setText(QStringLiteral("ARINC 429 · %1 · %2 kbps · %3")
            .arg(cfg.differential ? QStringLiteral("CH%1−CH%2").arg(cfg.chA).arg(cfg.chB)
                                  : QStringLiteral("CH%1").arg(cfg.chA))
            .arg(cfg.bitrate / 1000.0, 0, 'f', 1)
            .arg(cfg.oddParity ? QStringLiteral("Odd") : QStringLiteral("Even")));
        return;
    }
    if (m_activeBus == ProtocolBusKind::Mil1553) {
        const auto cfg = mil1553Config();
        m_summaryLabel->setText(QStringLiteral("MIL-STD-1553B · %1 · %2 Mbps")
            .arg(cfg.differential ? QStringLiteral("CH%1−CH%2").arg(cfg.chA).arg(cfg.chB)
                                  : QStringLiteral("CH%1").arg(cfg.chA))
            .arg(cfg.bitrate / 1e6, 0, 'f', 2));
        return;
    }
    if (m_activeBus == ProtocolBusKind::Spi) {
        const SpiDecoderConfig cfg = spiConfig();
        const QString orderStr = (cfg.bitOrder == SerialBitOrder::MsbFirst)
            ? QStringLiteral("MSB") : QStringLiteral("LSB");
        const QString sclkStr = QStringLiteral("CH%1").arg(cfg.sclkCh);
        const QString mosiStr = cfg.hasMosi() ? QStringLiteral("CH%1").arg(cfg.mosiCh) : QStringLiteral("禁用");
        const QString misoStr = cfg.hasMiso() ? QStringLiteral("CH%1").arg(cfg.misoCh) : QStringLiteral("禁用");
        const QString csStr = cfg.hasCs()
            ? QStringLiteral("CH%1(%2)").arg(cfg.csCh).arg(cfg.csActiveLow ? QStringLiteral("L") : QStringLiteral("H"))
            : QStringLiteral("无(Timeout)");
        QString txt = QStringLiteral("SPI Mode %1 · %2-bit %3 · SCLK=%4 MOSI=%5 MISO=%6 CS=%7")
            .arg(cfg.spiMode())
            .arg(cfg.wordBits)
            .arg(orderStr, sclkStr, mosiStr, misoStr, csStr);
        if (!cfg.hasMosi() && !cfg.hasMiso())
            txt += QStringLiteral(" · 请至少启用 MOSI/MISO 之一");
        else if (cfg.hasCs() && cfg.csCh == cfg.sclkCh)
            txt += QStringLiteral(" · CS 与 SCLK 通道冲突");
        m_summaryLabel->setText(txt);
        return;
    }

    const SerialDecoderConfig cfg = serialConfig();
    static const char *const kProto[] = {"UART", "RS-232", "RS-485", "RS-422"};
    static const char *const kPar[] = {"N", "E", "O", "M", "S"};
    static const char *const kRad[] = {"Hex", "ASCII", "Dec", "Bin"};
    const QString protoStr = QString::fromLatin1(kProto[qBound(0, int(cfg.protocol), 3)]);
    const QString wiring = cfg.differential ? QStringLiteral("双通道 A−B") : QStringLiteral("单通道");
    const QString parStr = QString::fromLatin1(kPar[qBound(0, int(cfg.parity), 4)]);
    const QString radStr = QString::fromLatin1(kRad[qBound(0, int(cfg.radix), 3)]);
    m_summaryLabel->setText(QStringLiteral("%1 · %2 · %3 bps · %4%5%6 · %7")
        .arg(protoStr, wiring)
        .arg(cfg.baudRate)
        .arg(cfg.dataBits)
        .arg(parStr)
        .arg(cfg.stopBits, 0, 'g', 2)
        .arg(radStr));
}

void ProtocolDockWidget::emitSerialConfig()
{
    if (m_updating) return;
    updateSummaryLabel();
    emit serialConfigChanged(serialConfig());
}

void ProtocolDockWidget::emitSpiConfig()
{
    if (m_updating) return;
    updateSummaryLabel();
    emit spiConfigChanged(spiConfig());
}

void ProtocolDockWidget::emitI2cConfig()
{
    if (m_updating) return;
    updateSummaryLabel();
    emit i2cConfigChanged(i2cConfig());
}

void ProtocolDockWidget::emitCanConfig()
{
    if (m_updating) return;
    updateSummaryLabel();
    emit canConfigChanged(canConfig());
}

void ProtocolDockWidget::emitArinc429Config()
{
    if (m_updating) return;
    updateSummaryLabel();
    emit arinc429ConfigChanged(arinc429Config());
}

void ProtocolDockWidget::emitMil1553Config()
{
    if (m_updating) return;
    updateSummaryLabel();
    emit mil1553ConfigChanged(mil1553Config());
}

I2cDecoderConfig ProtocolDockWidget::i2cConfig() const
{
    I2cDecoderConfig cfg;
    cfg.sclCh = m_i2cSclCombo ? m_i2cSclCombo->currentData().toInt() : 0;
    cfg.sdaCh = m_i2cSdaCombo ? m_i2cSdaCombo->currentData().toInt() : 1;
    cfg.sclThreshV = m_i2cSclThreshSpin ? m_i2cSclThreshSpin->value() : 1.65;
    cfg.sdaThreshV = m_i2cSdaThreshSpin ? m_i2cSdaThreshSpin->value() : 1.65;
    cfg.hysteresisV = m_i2cHystSpin ? m_i2cHystSpin->value() : 0.20;
    cfg.includeRwInAddress = m_i2cIncludeRwCheck && m_i2cIncludeRwCheck->isChecked();
    cfg.radix = static_cast<SerialDisplayRadix>(m_i2cRadixCombo ? m_i2cRadixCombo->currentData().toInt() : 0);
    cfg.showBusOverlay = !m_i2cShowBusCheck || m_i2cShowBusCheck->isChecked();
    cfg.showThresholdLine = m_i2cShowThreshCheck && m_i2cShowThreshCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::syncI2cUi(const I2cDecoderConfig &cfg)
{
    m_updating = true;
    if (m_i2cSclCombo) m_i2cSclCombo->setCurrentIndex(qMax(0, m_i2cSclCombo->findData(cfg.sclCh)));
    if (m_i2cSdaCombo) m_i2cSdaCombo->setCurrentIndex(qMax(0, m_i2cSdaCombo->findData(cfg.sdaCh)));
    if (m_i2cSclThreshSpin) m_i2cSclThreshSpin->setValue(cfg.sclThreshV);
    if (m_i2cSdaThreshSpin) m_i2cSdaThreshSpin->setValue(cfg.sdaThreshV);
    if (m_i2cHystSpin) m_i2cHystSpin->setValue(cfg.hysteresisV);
    if (m_i2cIncludeRwCheck) m_i2cIncludeRwCheck->setChecked(cfg.includeRwInAddress);
    if (m_i2cRadixCombo) m_i2cRadixCombo->setCurrentIndex(qMax(0, m_i2cRadixCombo->findData(int(cfg.radix))));
    if (m_i2cShowBusCheck) m_i2cShowBusCheck->setChecked(cfg.showBusOverlay);
    if (m_i2cShowThreshCheck) m_i2cShowThreshCheck->setChecked(cfg.showThresholdLine);
    m_updating = false;
    updateSummaryLabel();
}

CanDecoderConfig ProtocolDockWidget::canConfig() const
{
    CanDecoderConfig cfg;
    cfg.differential = m_canDiffCheck && m_canDiffCheck->isChecked();
    cfg.chA = m_canChACombo ? m_canChACombo->currentData().toInt() : 0;
    cfg.chB = m_canChBCombo ? m_canChBCombo->currentData().toInt() : 1;
    if (m_canBitrateCombo) {
        bool ok = false;
        const int br = m_canBitrateCombo->currentText().trimmed().toInt(&ok);
        cfg.bitrate = (ok && br >= 5000) ? br : 500000;
    }
    cfg.samplePointPct = m_canSamplePtSpin ? m_canSamplePtSpin->value() : 75.0;
    cfg.thresholdV = m_canThreshSpin ? m_canThreshSpin->value() : 1.50;
    cfg.hysteresisV = m_canHystSpin ? m_canHystSpin->value() : 0.20;
    cfg.invertLogic = m_canInvertCheck && m_canInvertCheck->isChecked();
    cfg.enableDbc = m_canDbcCheck && m_canDbcCheck->isChecked();
    cfg.dbcFilePath = m_canDbcPathEdit ? QDir::fromNativeSeparators(m_canDbcPathEdit->text().trimmed()) : QString();
    cfg.radix = static_cast<SerialDisplayRadix>(m_canRadixCombo ? m_canRadixCombo->currentData().toInt() : 0);
    cfg.showBusOverlay = !m_canShowBusCheck || m_canShowBusCheck->isChecked();
    cfg.showThresholdLine = m_canShowThreshCheck && m_canShowThreshCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::syncCanUi(const CanDecoderConfig &cfg)
{
    m_updating = true;
    if (m_canDiffCheck) m_canDiffCheck->setChecked(cfg.differential);
    if (m_canChACombo) m_canChACombo->setCurrentIndex(qMax(0, m_canChACombo->findData(cfg.chA)));
    if (m_canChBCombo) {
        m_canChBCombo->setCurrentIndex(qMax(0, m_canChBCombo->findData(cfg.chB)));
        m_canChBCombo->setEnabled(cfg.differential);
    }
    if (m_canBitrateCombo) m_canBitrateCombo->setCurrentText(QString::number(cfg.bitrate));
    if (m_canSamplePtSpin) m_canSamplePtSpin->setValue(cfg.samplePointPct);
    if (m_canThreshSpin) m_canThreshSpin->setValue(cfg.thresholdV);
    if (m_canHystSpin) m_canHystSpin->setValue(cfg.hysteresisV);
    if (m_canInvertCheck) m_canInvertCheck->setChecked(cfg.invertLogic);
    if (m_canDbcCheck) m_canDbcCheck->setChecked(cfg.enableDbc);
    if (m_canDbcPathEdit) m_canDbcPathEdit->setText(QDir::toNativeSeparators(cfg.dbcFilePath));
    if (m_canRadixCombo) m_canRadixCombo->setCurrentIndex(qMax(0, m_canRadixCombo->findData(int(cfg.radix))));
    if (m_canShowBusCheck) m_canShowBusCheck->setChecked(cfg.showBusOverlay);
    if (m_canShowThreshCheck) m_canShowThreshCheck->setChecked(cfg.showThresholdLine);
    m_updating = false;
    updateSummaryLabel();
}

Arinc429DecoderConfig ProtocolDockWidget::arinc429Config() const
{
    Arinc429DecoderConfig cfg;
    cfg.differential = !m_a429DiffCheck || m_a429DiffCheck->isChecked();
    cfg.chA = m_a429ChACombo ? m_a429ChACombo->currentData().toInt() : 0;
    cfg.chB = m_a429ChBCombo ? m_a429ChBCombo->currentData().toInt() : 1;
    if (m_a429BitrateCombo) {
        bool ok = false;
        const int br = m_a429BitrateCombo->currentText().trimmed().toInt(&ok);
        cfg.bitrate = (ok && br >= 1000) ? br : 100000;
    }
    cfg.highThreshV = m_a429HighThreshSpin ? m_a429HighThreshSpin->value() : 3.0;
    cfg.lowThreshV = m_a429LowThreshSpin ? m_a429LowThreshSpin->value() : -3.0;
    cfg.hysteresisV = m_a429HystSpin ? m_a429HystSpin->value() : 0.5;
    cfg.oddParity = !m_a429ParityCombo || m_a429ParityCombo->currentData().toBool();
    cfg.decodeEngineeringUnits = !m_a429EngCheck || m_a429EngCheck->isChecked();
    cfg.radix = static_cast<SerialDisplayRadix>(m_a429RadixCombo ? m_a429RadixCombo->currentData().toInt() : 0);
    cfg.showBusOverlay = !m_a429ShowBusCheck || m_a429ShowBusCheck->isChecked();
    cfg.showThresholdLine = m_a429ShowThreshCheck && m_a429ShowThreshCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::syncArinc429Ui(const Arinc429DecoderConfig &cfg)
{
    m_updating = true;
    if (m_a429DiffCheck) m_a429DiffCheck->setChecked(cfg.differential);
    if (m_a429ChACombo) m_a429ChACombo->setCurrentIndex(qMax(0, m_a429ChACombo->findData(cfg.chA)));
    if (m_a429ChBCombo) {
        m_a429ChBCombo->setCurrentIndex(qMax(0, m_a429ChBCombo->findData(cfg.chB)));
        m_a429ChBCombo->setEnabled(cfg.differential);
    }
    if (m_a429BitrateCombo) m_a429BitrateCombo->setCurrentText(QString::number(cfg.bitrate));
    if (m_a429HighThreshSpin) m_a429HighThreshSpin->setValue(cfg.highThreshV);
    if (m_a429LowThreshSpin) m_a429LowThreshSpin->setValue(cfg.lowThreshV);
    if (m_a429HystSpin) m_a429HystSpin->setValue(cfg.hysteresisV);
    if (m_a429ParityCombo) m_a429ParityCombo->setCurrentIndex(cfg.oddParity ? 0 : 1);
    if (m_a429EngCheck) m_a429EngCheck->setChecked(cfg.decodeEngineeringUnits);
    if (m_a429RadixCombo) m_a429RadixCombo->setCurrentIndex(qMax(0, m_a429RadixCombo->findData(int(cfg.radix))));
    if (m_a429ShowBusCheck) m_a429ShowBusCheck->setChecked(cfg.showBusOverlay);
    if (m_a429ShowThreshCheck) m_a429ShowThreshCheck->setChecked(cfg.showThresholdLine);
    m_updating = false;
    updateSummaryLabel();
}

Mil1553DecoderConfig ProtocolDockWidget::mil1553Config() const
{
    Mil1553DecoderConfig cfg;
    cfg.differential = !m_m1553DiffCheck || m_m1553DiffCheck->isChecked();
    cfg.chA = m_m1553ChACombo ? m_m1553ChACombo->currentData().toInt() : 0;
    cfg.chB = m_m1553ChBCombo ? m_m1553ChBCombo->currentData().toInt() : 1;
    if (m_m1553BitrateCombo) {
        bool ok = false;
        const int br = m_m1553BitrateCombo->currentText().trimmed().toInt(&ok);
        cfg.bitrate = (ok && br >= 100000) ? br : 1000000;
    }
    cfg.highThreshV = m_m1553HighThreshSpin ? m_m1553HighThreshSpin->value() : 2.0;
    cfg.lowThreshV = m_m1553LowThreshSpin ? m_m1553LowThreshSpin->value() : -2.0;
    cfg.hysteresisV = m_m1553HystSpin ? m_m1553HystSpin->value() : 0.3;
    cfg.checkTransactionRules = !m_m1553TxRuleCheck || m_m1553TxRuleCheck->isChecked();
    cfg.radix = static_cast<SerialDisplayRadix>(m_m1553RadixCombo ? m_m1553RadixCombo->currentData().toInt() : 0);
    cfg.showBusOverlay = !m_m1553ShowBusCheck || m_m1553ShowBusCheck->isChecked();
    cfg.showThresholdLine = m_m1553ShowThreshCheck && m_m1553ShowThreshCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::syncMil1553Ui(const Mil1553DecoderConfig &cfg)
{
    m_updating = true;
    if (m_m1553DiffCheck) m_m1553DiffCheck->setChecked(cfg.differential);
    if (m_m1553ChACombo) m_m1553ChACombo->setCurrentIndex(qMax(0, m_m1553ChACombo->findData(cfg.chA)));
    if (m_m1553ChBCombo) {
        m_m1553ChBCombo->setCurrentIndex(qMax(0, m_m1553ChBCombo->findData(cfg.chB)));
        m_m1553ChBCombo->setEnabled(cfg.differential);
    }
    if (m_m1553BitrateCombo) m_m1553BitrateCombo->setCurrentText(QString::number(cfg.bitrate));
    if (m_m1553HighThreshSpin) m_m1553HighThreshSpin->setValue(cfg.highThreshV);
    if (m_m1553LowThreshSpin) m_m1553LowThreshSpin->setValue(cfg.lowThreshV);
    if (m_m1553HystSpin) m_m1553HystSpin->setValue(cfg.hysteresisV);
    if (m_m1553TxRuleCheck) m_m1553TxRuleCheck->setChecked(cfg.checkTransactionRules);
    if (m_m1553RadixCombo) m_m1553RadixCombo->setCurrentIndex(qMax(0, m_m1553RadixCombo->findData(int(cfg.radix))));
    if (m_m1553ShowBusCheck) m_m1553ShowBusCheck->setChecked(cfg.showBusOverlay);
    if (m_m1553ShowThreshCheck) m_m1553ShowThreshCheck->setChecked(cfg.showThresholdLine);
    m_updating = false;
    updateSummaryLabel();
}

SerialDecoderConfig ProtocolDockWidget::serialConfig() const
{
    SerialDecoderConfig cfg;
    cfg.protocol = static_cast<SerialProtocol>(qBound(0, m_serProtoIndex, 3));
    cfg.differential = m_serDiffBtns[1] && m_serDiffBtns[1]->isChecked();
    cfg.chA = m_serChACombo ? m_serChACombo->currentIndex() : 0;
    cfg.chB = m_serChBCombo ? m_serChBCombo->currentIndex() : 1;
    cfg.enableRx = m_serRxEnableCheck ? m_serRxEnableCheck->isChecked() : true;
    cfg.rxChA = m_serRxChACombo ? m_serRxChACombo->currentIndex() : 2;
    cfg.rxChB = m_serRxChBCombo ? m_serRxChBCombo->currentIndex() : 3;
    if (m_serBaudCombo) {
        bool ok = false;
        const int typed = m_serBaudCombo->currentText().trimmed().toInt(&ok);
        cfg.baudRate = ok && typed >= 50 ? typed : m_serBaudCombo->currentData().toInt();
        if (cfg.baudRate < 50) cfg.baudRate = 115200;
    }
    if (m_serDataBitsCombo) cfg.dataBits = m_serDataBitsCombo->currentData().toInt();
    if (cfg.dataBits < 5 || cfg.dataBits > 9) cfg.dataBits = 8;
    if (m_serParityCombo) cfg.parity = static_cast<SerialParity>(m_serParityCombo->currentData().toInt());
    if (m_serStopBitsCombo) cfg.stopBits = m_serStopBitsCombo->currentData().toDouble();
    if (cfg.stopBits <= 0.0) cfg.stopBits = 1.0;
    if (m_serOrderCombo) cfg.bitOrder = static_cast<SerialBitOrder>(m_serOrderCombo->currentData().toInt());
    if (m_serThreshSpin) cfg.thresholdV = m_serThreshSpin->value();
    if (m_serHystSpin) cfg.hysteresisV = m_serHystSpin->value();
    cfg.invertLogic = m_serInvertCheck && m_serInvertCheck->isChecked();
    cfg.packetGapChars = m_serGapSpin ? m_serGapSpin->value() : 3.5;
    cfg.decodeModbusRtu = m_serModbusCheck && m_serModbusCheck->isChecked();
    cfg.radix = static_cast<SerialDisplayRadix>(qBound(0, m_serRadixIndex, 3));
    cfg.showBusOverlay = !m_serShowBusCheck || m_serShowBusCheck->isChecked();
    cfg.showThresholdLine = m_serShowThreshCheck && m_serShowThreshCheck->isChecked();
    cfg.showDiffTrace = !m_serShowDiffCheck || m_serShowDiffCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::syncSerialUi(const SerialDecoderConfig &cfg)
{
    m_updating = true;
    m_serProtoIndex = qBound(0, static_cast<int>(cfg.protocol), 3);
    if (m_serProtoBtns[m_serProtoIndex]) m_serProtoBtns[m_serProtoIndex]->setChecked(true);
    if (m_serDiffBtns[cfg.differential ? 1 : 0]) m_serDiffBtns[cfg.differential ? 1 : 0]->setChecked(true);
    if (m_serChACombo) m_serChACombo->setCurrentIndex(qBound(0, cfg.chA, 31));
    if (m_serChBCombo) m_serChBCombo->setCurrentIndex(qBound(0, cfg.chB, 31));
    if (m_serRxEnableCheck) m_serRxEnableCheck->setChecked(cfg.enableRx);
    if (m_serRxChACombo) m_serRxChACombo->setCurrentIndex(qBound(0, cfg.rxChA, 31));
    if (m_serRxChBCombo) m_serRxChBCombo->setCurrentIndex(qBound(0, cfg.rxChB, 31));
    if (m_serThreshSpin) m_serThreshSpin->setValue(cfg.thresholdV);
    if (m_serHystSpin) m_serHystSpin->setValue(cfg.hysteresisV);
    if (m_serInvertCheck) m_serInvertCheck->setChecked(cfg.invertLogic);
    if (m_serBaudCombo) {
        const int idx = m_serBaudCombo->findData(cfg.baudRate);
        if (idx >= 0) m_serBaudCombo->setCurrentIndex(idx);
        else m_serBaudCombo->setCurrentText(QString::number(cfg.baudRate));
    }
    if (m_serDataBitsCombo) {
        const int idx = m_serDataBitsCombo->findData(cfg.dataBits);
        if (idx >= 0) m_serDataBitsCombo->setCurrentIndex(idx);
    }
    if (m_serParityCombo) {
        const int idx = m_serParityCombo->findData(static_cast<int>(cfg.parity));
        if (idx >= 0) m_serParityCombo->setCurrentIndex(idx);
    }
    if (m_serStopBitsCombo) {
        const int idx = m_serStopBitsCombo->findData(cfg.stopBits);
        if (idx >= 0) m_serStopBitsCombo->setCurrentIndex(idx);
    }
    if (m_serOrderCombo) {
        const int idx = m_serOrderCombo->findData(static_cast<int>(cfg.bitOrder));
        if (idx >= 0) m_serOrderCombo->setCurrentIndex(idx);
    }
    m_serRadixIndex = qBound(0, static_cast<int>(cfg.radix), 3);
    if (m_serRadixBtns[m_serRadixIndex]) m_serRadixBtns[m_serRadixIndex]->setChecked(true);
    if (m_serGapSpin) m_serGapSpin->setValue(cfg.packetGapChars);
    if (m_serModbusCheck) m_serModbusCheck->setChecked(cfg.decodeModbusRtu);
    if (m_serShowBusCheck) m_serShowBusCheck->setChecked(cfg.showBusOverlay);
    if (m_serShowThreshCheck) m_serShowThreshCheck->setChecked(cfg.showThresholdLine);
    if (m_serShowDiffCheck) m_serShowDiffCheck->setChecked(cfg.showDiffTrace);
    updateSerialFieldVisibility();
    updateSummaryLabel();
    m_updating = false;
}

SpiDecoderConfig ProtocolDockWidget::spiConfig() const
{
    SpiDecoderConfig cfg;
    cfg.sclkCh = m_spiSclkCombo ? qBound(0, m_spiSclkCombo->currentData().toInt(), 31) : 0;
    cfg.mosiCh = m_spiMosiCombo ? m_spiMosiCombo->currentData().toInt() : 1;
    cfg.misoCh = m_spiMisoCombo ? m_spiMisoCombo->currentData().toInt() : 2;
    cfg.csCh   = m_spiCsCombo   ? m_spiCsCombo->currentData().toInt()   : 3;
    cfg.setSpiMode(qBound(0, m_spiModeIndex, 3));
    if (m_spiWordBitsCombo) {
        bool ok = false;
        const int typed = m_spiWordBitsCombo->currentText().trimmed().toInt(&ok);
        const int wb = ok ? typed : m_spiWordBitsCombo->currentData().toInt();
        cfg.wordBits = qBound(4, wb > 0 ? wb : 8, 32);
    }
    cfg.bitOrder = (m_spiBitOrderIndex == 0) ? SerialBitOrder::LsbFirst : SerialBitOrder::MsbFirst;
    cfg.csActiveLow = m_spiCsPolCombo ? m_spiCsPolCombo->currentData().toBool() : true;
    cfg.idleTimeoutUs = m_spiIdleTimeoutSpin ? m_spiIdleTimeoutSpin->value() : 10.0;
    cfg.thresholdV = m_spiThreshSpin ? m_spiThreshSpin->value() : 1.65;
    cfg.hysteresisV = m_spiHystSpin ? m_spiHystSpin->value() : 0.20;
    cfg.perChannelThreshold = m_spiPerChCheck && m_spiPerChCheck->isChecked();
    cfg.sclkThreshV = m_spiSclkThreshSpin ? m_spiSclkThreshSpin->value() : cfg.thresholdV;
    cfg.mosiThreshV = m_spiMosiThreshSpin ? m_spiMosiThreshSpin->value() : cfg.thresholdV;
    cfg.misoThreshV = m_spiMisoThreshSpin ? m_spiMisoThreshSpin->value() : cfg.thresholdV;
    cfg.csThreshV   = m_spiCsThreshSpin   ? m_spiCsThreshSpin->value()   : cfg.thresholdV;
    cfg.radix = static_cast<SerialDisplayRadix>(qBound(0, m_spiRadixIndex, 3));
    cfg.showBusOverlay = !m_spiShowBusCheck || m_spiShowBusCheck->isChecked();
    cfg.showThresholdLine = m_spiShowThreshCheck && m_spiShowThreshCheck->isChecked();
    return cfg;
}

void ProtocolDockWidget::syncSpiUi(const SpiDecoderConfig &cfg)
{
    m_updating = true;
    if (m_spiSclkCombo) {
        const int idx = m_spiSclkCombo->findData(qBound(0, cfg.sclkCh, 31));
        m_spiSclkCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    if (m_spiMosiCombo) {
        const int idx = m_spiMosiCombo->findData(cfg.mosiCh >= 0 && cfg.mosiCh < 32 ? cfg.mosiCh : -1);
        m_spiMosiCombo->setCurrentIndex(idx >= 0 ? idx : 0);
        if (cfg.hasMosi()) m_lastValidMosiCh = cfg.mosiCh;
    }
    if (m_spiMisoCombo) {
        const int idx = m_spiMisoCombo->findData(cfg.misoCh >= 0 && cfg.misoCh < 32 ? cfg.misoCh : -1);
        m_spiMisoCombo->setCurrentIndex(idx >= 0 ? idx : 0);
        if (cfg.hasMiso()) m_lastValidMisoCh = cfg.misoCh;
    }
    if (m_spiCsCombo) {
        const int idx = m_spiCsCombo->findData(cfg.csCh >= 0 && cfg.csCh < 32 ? cfg.csCh : -1);
        m_spiCsCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    }

    m_spiModeIndex = qBound(0, cfg.spiMode(), 3);
    if (m_spiModeBtns[m_spiModeIndex])
        m_spiModeBtns[m_spiModeIndex]->setChecked(true);

    if (m_spiWordBitsCombo) {
        const int wb = qBound(4, cfg.wordBits, 32);
        const int idx = m_spiWordBitsCombo->findData(wb);
        if (idx >= 0) {
            m_spiWordBitsCombo->setCurrentIndex(idx);
            m_spiWordBitsCombo->setEditText(QString::number(wb));
        } else {
            m_spiWordBitsCombo->setCurrentText(QString::number(wb));
        }
    }

    m_spiBitOrderIndex = (cfg.bitOrder == SerialBitOrder::LsbFirst) ? 0 : 1;
    if (m_spiBitOrderBtns[m_spiBitOrderIndex])
        m_spiBitOrderBtns[m_spiBitOrderIndex]->setChecked(true);

    if (m_spiCsPolCombo) {
        const int idx = m_spiCsPolCombo->findData(cfg.csActiveLow);
        m_spiCsPolCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    if (m_spiIdleTimeoutSpin) m_spiIdleTimeoutSpin->setValue(cfg.idleTimeoutUs);

    if (m_spiThreshSpin) m_spiThreshSpin->setValue(cfg.thresholdV);
    if (m_spiHystSpin) m_spiHystSpin->setValue(cfg.hysteresisV);
    if (m_spiPerChCheck) m_spiPerChCheck->setChecked(cfg.perChannelThreshold);
    if (m_spiSclkThreshSpin) m_spiSclkThreshSpin->setValue(cfg.sclkThreshV);
    if (m_spiMosiThreshSpin) m_spiMosiThreshSpin->setValue(cfg.mosiThreshV);
    if (m_spiMisoThreshSpin) m_spiMisoThreshSpin->setValue(cfg.misoThreshV);
    if (m_spiCsThreshSpin) m_spiCsThreshSpin->setValue(cfg.csThreshV);

    m_spiRadixIndex = qBound(0, static_cast<int>(cfg.radix), 3);
    if (m_spiRadixBtns[m_spiRadixIndex])
        m_spiRadixBtns[m_spiRadixIndex]->setChecked(true);
    if (m_spiShowBusCheck) m_spiShowBusCheck->setChecked(cfg.showBusOverlay);
    if (m_spiShowThreshCheck) m_spiShowThreshCheck->setChecked(cfg.showThresholdLine);

    updateSpiFieldVisibility();
    updateSummaryLabel();
    m_updating = false;
}

QLabel *ProtocolDockWidget::oversampleLabelForBus(ProtocolBusKind bus) const
{
    switch (bus) {
    case ProtocolBusKind::Spi:      return m_spiSignalInfoLabel;
    case ProtocolBusKind::I2c:      return m_i2cOversampleLabel;
    case ProtocolBusKind::Can:      return m_canOversampleLabel;
    case ProtocolBusKind::Arinc429: return m_a429OversampleLabel;
    case ProtocolBusKind::Mil1553:  return m_m1553OversampleLabel;
    case ProtocolBusKind::Serial:
    default:                        return m_serOversampleLabel;
    }
}

void ProtocolDockWidget::setSerialOversampleInfo(double sampleRate, int baudRate)
{
    if (sampleRate > 0.0) m_lastKnownSampleRate = sampleRate;
    if (!m_serOversampleLabel) return;
    if (sampleRate <= 0.0 || baudRate <= 0) {
        m_serOversampleLabel->setText(QStringLiteral("等待采样数据"));
        m_serOversampleLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
        return;
    }
    const double ratio = sampleRate / double(baudRate);
    const QString rateStr = ScopeDsp::formatSiValue(sampleRate, QStringLiteral("Hz"), 3);
    if (ratio < 2.0) {
        m_serOversampleLabel->setText(QStringLiteral("%1 · 仅 %2x/位 (欠采样告警! 请提高采样率)")
            .arg(rateStr).arg(ratio, 0, 'f', 1));
        m_serOversampleLabel->setStyleSheet(QStringLiteral("color:#F05454; font-size:11px; font-weight:bold;"));
    } else if (ratio < 4.0) {
        m_serOversampleLabel->setText(QStringLiteral("%1 · 仅 %2x/位 (建议 ≥4x)")
            .arg(rateStr).arg(ratio, 0, 'f', 1));
        m_serOversampleLabel->setStyleSheet(QStringLiteral("color:#F0AD4E; font-size:11px; font-weight:bold;"));
    } else {
        m_serOversampleLabel->setText(QStringLiteral("%1 · %2x/位")
            .arg(rateStr).arg(ratio, 0, 'f', 1));
        m_serOversampleLabel->setStyleSheet(QStringLiteral("color:#7FE0FF; font-size:11px;"));
    }
}

void ProtocolDockWidget::setSpiSignalInfo(double sampleRate, double measuredSclkHz, double samplesPerSclk)
{
    if (sampleRate > 0.0) m_lastKnownSampleRate = sampleRate;
    if (!m_spiSignalInfoLabel) return;
    if (sampleRate <= 0.0) {
        m_spiSignalInfoLabel->setText(QStringLiteral("等待采样数据"));
        m_spiSignalInfoLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
        return;
    }
    const QString rateStr = ScopeDsp::formatSiValue(sampleRate, QStringLiteral("Hz"), 3);
    if (measuredSclkHz <= 0.0 || samplesPerSclk <= 0.0) {
        m_spiSignalInfoLabel->setText(QStringLiteral("采样 %1 · 等待 SCLK 边沿").arg(rateStr));
        m_spiSignalInfoLabel->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
        return;
    }
    const QString sclkStr = ScopeDsp::formatSiValue(measuredSclkHz, QStringLiteral("Hz"), 3);
    if (samplesPerSclk < 2.0) {
        m_spiSignalInfoLabel->setText(QStringLiteral("采样 %1 · SCLK %2 · %3 点/clk (欠采样告警)")
            .arg(rateStr, sclkStr).arg(samplesPerSclk, 0, 'f', 1));
        m_spiSignalInfoLabel->setStyleSheet(QStringLiteral("color:#F05454; font-size:11px; font-weight:bold;"));
    } else if (samplesPerSclk < 4.0) {
        m_spiSignalInfoLabel->setText(QStringLiteral("采样 %1 · SCLK %2 · %3 点/clk (建议 ≥4)")
            .arg(rateStr, sclkStr).arg(samplesPerSclk, 0, 'f', 1));
        m_spiSignalInfoLabel->setStyleSheet(QStringLiteral("color:#F0AD4E; font-size:11px; font-weight:bold;"));
    } else {
        m_spiSignalInfoLabel->setText(QStringLiteral("采样 %1 · SCLK %2 · %3 点/clk")
            .arg(rateStr, sclkStr).arg(samplesPerSclk, 0, 'f', 1));
        m_spiSignalInfoLabel->setStyleSheet(QStringLiteral("color:#7FE0FF; font-size:11px;"));
    }
}

void ProtocolDockWidget::setBusOversampleInfo(ProtocolBusKind bus, double sampleRate)
{
    if (sampleRate > 0.0) m_lastKnownSampleRate = sampleRate;
    QLabel *lbl = oversampleLabelForBus(bus);
    if (!lbl || !isGenericBusKind(bus)) return;

    if (sampleRate <= 0.0) {
        lbl->setText(QStringLiteral("等待采样数据"));
        lbl->setStyleSheet(QStringLiteral("color:#8EA2B8; font-size:11px;"));
        return;
    }
    const QString rateStr = ScopeDsp::formatSiValue(sampleRate, QStringLiteral("Hz"), 3);

    if (bus == ProtocolBusKind::I2c) {
        const double r100 = sampleRate / 100000.0;
        const double r400 = sampleRate / 400000.0;
        if (r100 < 4.0) {
            lbl->setText(QStringLiteral("%1 · 100k 仅 %2x/clk (欠采样告警! 请切 ≥500 kSa/s)")
                .arg(rateStr).arg(r100, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F05454; font-size:11px; font-weight:bold;"));
        } else if (r400 < 4.0) {
            lbl->setText(QStringLiteral("%1 · 100k(%2x 正常) / 400k(%3x 偏低，400k 建议 ≥2 MSa/s)")
                .arg(rateStr).arg(r100, 0, 'f', 1).arg(r400, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F0AD4E; font-size:11px; font-weight:bold;"));
        } else {
            lbl->setText(QStringLiteral("%1 · 100k(%2x) / 400k(%3x 充足)")
                .arg(rateStr).arg(r100, 0, 'f', 1).arg(r400, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#7FE0FF; font-size:11px;"));
        }
        return;
    }

    if (bus == ProtocolBusKind::Can) {
        const int br = qMax(1, canConfig().bitrate);
        const double ratio = sampleRate / double(br);
        if (ratio < 3.0) {
            const QString minNeed = ScopeDsp::formatSiValue(double(br) * 4.0, QStringLiteral("Hz"), 2);
            lbl->setText(QStringLiteral("%1 · 仅 %2x/位 (欠采样告警! 需 ≥%3，WD6522 ≤1M 请降波特率或切 WD7104)")
                .arg(rateStr).arg(ratio, 0, 'f', 1).arg(minNeed));
            lbl->setStyleSheet(QStringLiteral("color:#F05454; font-size:11px; font-weight:bold;"));
        } else if (ratio < 6.0) {
            lbl->setText(QStringLiteral("%1 · %2x/位 (临界，CAN 位填充建议 ≥8x)")
                .arg(rateStr).arg(ratio, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F0AD4E; font-size:11px; font-weight:bold;"));
        } else {
            lbl->setText(QStringLiteral("%1 · %2x/位 (过采样充足)")
                .arg(rateStr).arg(ratio, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#7FE0FF; font-size:11px;"));
        }
        return;
    }

    if (bus == ProtocolBusKind::Arinc429) {
        const int br = qMax(1, arinc429Config().bitrate);
        const double ratio = sampleRate / double(br);
        const double halfPts = ratio * 0.5;
        if (ratio < 4.0) {
            lbl->setText(QStringLiteral("%1 · 仅 %2x/位 (RZ 半位脉冲欠采样! 需 ≥4x)")
                .arg(rateStr).arg(ratio, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F05454; font-size:11px; font-weight:bold;"));
        } else if (ratio < 8.0) {
            lbl->setText(QStringLiteral("%1 · %2x/位 (RZ 半位 %3 点，建议 ≥8x)")
                .arg(rateStr).arg(ratio, 0, 'f', 1).arg(halfPts, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F0AD4E; font-size:11px; font-weight:bold;"));
        } else {
            lbl->setText(QStringLiteral("%1 · %2x/位 (RZ 半位 %3 点，充足)")
                .arg(rateStr).arg(ratio, 0, 'f', 1).arg(halfPts, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#7FE0FF; font-size:11px;"));
        }
        return;
    }

    if (bus == ProtocolBusKind::Mil1553) {
        const int br = qMax(1, mil1553Config().bitrate);
        const double ratio = sampleRate / double(br);
        const double halfPts = ratio * 0.5;
        if (ratio < 4.0) {
            lbl->setText(QStringLiteral("%1 · 仅 %2x/位 (奈奎斯特欠采样! 1553B 曼彻斯特码需 ≥5 MSa/s，请切 WD7104 高速档)")
                .arg(rateStr).arg(ratio, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F05454; font-size:11px; font-weight:bold;"));
        } else if (ratio < 8.0) {
            lbl->setText(QStringLiteral("%1 · %2x/位 (曼彻斯特半位 %3 点，建议 ≥10 MSa/s)")
                .arg(rateStr).arg(ratio, 0, 'f', 1).arg(halfPts, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#F0AD4E; font-size:11px; font-weight:bold;"));
        } else {
            lbl->setText(QStringLiteral("%1 · %2x/位 (曼彻斯特过采样充足)")
                .arg(rateStr).arg(ratio, 0, 'f', 1));
            lbl->setStyleSheet(QStringLiteral("color:#7FE0FF; font-size:11px;"));
        }
    }
}

void ProtocolDockWidget::setFullDecodeProgress(bool running, int percent, const QString &text)
{
    if (m_serFullDecodeBtn) m_serFullDecodeBtn->setEnabled(!running);
    if (m_serForceReparseBtn) m_serForceReparseBtn->setEnabled(!running);
    if (m_serCancelFullBtn) {
        m_serCancelFullBtn->setVisible(running);
        m_serCancelFullBtn->setEnabled(running);
    }
    if (m_serFullProgress) {
        m_serFullProgress->setVisible(running);
        m_serFullProgress->setValue(qBound(0, percent, 100));
    }
    if (m_serFullStatus && !text.isEmpty())
        m_serFullStatus->setText(text);
}

void ProtocolDockWidget::setSerialFullDecodeProgress(bool running, int percent, const QString &text)
{
    setFullDecodeProgress(running, percent, text);
}
