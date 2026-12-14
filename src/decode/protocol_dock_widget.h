#ifndef PROTOCOL_DOCK_WIDGET_H
#define PROTOCOL_DOCK_WIDGET_H

#include "bus_protocol_decoders.h"
#include "protocol_error_monitor.h"
#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QScrollArea>
#include <QWidget>

class ProtocolPanel;
class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QResizeEvent;
class QSpinBox;
class QSplitter;
class QStackedWidget;

class ProtocolDockWidget : public QWidget
{
    Q_OBJECT
public:
    explicit ProtocolDockWidget(ProtocolPanel *liveTable,
                                ProtocolPanel *replayTable,
                                QWidget *parent = nullptr);
    ~ProtocolDockWidget() override = default;

    void setLiveMode(bool live);
    void setRecordReplayMode(bool recordReplay);
    void setConfigVisible(bool visible);
    void setReservedBus(const QString &name);
    void setActiveBus(ProtocolBusKind bus);
    ProtocolBusKind activeBus() const { return m_activeBus; }

    void syncSerialUi(const SerialDecoderConfig &cfg);
    void setSerialOversampleInfo(double sampleRate, int baudRate);
    void setSerialFullDecodeProgress(bool running, int percent, const QString &text = QString());
    SerialDecoderConfig serialConfig() const;

    void syncSpiUi(const SpiDecoderConfig &cfg);
    SpiDecoderConfig spiConfig() const;
    void setSpiSignalInfo(double sampleRate, double measuredSclkHz, double samplesPerSclk);
    void setBusOversampleInfo(ProtocolBusKind bus, double sampleRate);
    void setFullDecodeProgress(bool running, int percent, const QString &text = QString());

    void syncI2cUi(const I2cDecoderConfig &cfg);
    I2cDecoderConfig i2cConfig() const;
    void syncCanUi(const CanDecoderConfig &cfg);
    CanDecoderConfig canConfig() const;
    void syncArinc429Ui(const Arinc429DecoderConfig &cfg);
    Arinc429DecoderConfig arinc429Config() const;
    void syncMil1553Ui(const Mil1553DecoderConfig &cfg);
    Mil1553DecoderConfig mil1553Config() const;

    // 示波模式异常监控抓捕面板接口
    ProtocolErrorMonitorConfig monitorConfig() const;
    void setMonitorRunning(bool running);
    void updateMonitorStats(const ProtocolErrorMonitorStats &stats);
    void appendMonitorEvent(const ProtocolErrorEvent &event);
    void clearMonitorEvents();

    ProtocolPanel *liveProtocolPanel() const { return m_liveTable; }
    ProtocolPanel *replayProtocolPanel() const { return m_replayTable; }

    // 测试与 UI 检查访问器
    QPushButton *serialProtocolButton(int idx) const { return (idx >= 0 && idx < 4) ? m_serProtoBtns[idx] : nullptr; }
    QPushButton *serialDiffButton(int idx) const { return (idx >= 0 && idx < 2) ? m_serDiffBtns[idx] : nullptr; }
    QPushButton *serialFullDecodeButton() const { return m_serFullDecodeBtn; }
    QPushButton *serialForceReparseButton() const { return m_serForceReparseBtn; }
    QPushButton *toggleConfigButton() const { return m_toggleCfgBtn; }
    QWidget *configScrollArea() const { return m_configScroll; }
    QWidget *replayBox() const { return m_serReplayBox; }
    QWidget *liveMonitorBox() const { return m_liveMonitorBox; }
    QSplitter *splitter() const { return m_splitter; }
    QCheckBox *serialModbusCheck() const { return m_serModbusCheck; }
    QCheckBox *canDbcCheck() const { return m_canDbcCheck; }
    QLineEdit *canDbcPathEdit() const { return m_canDbcPathEdit; }
    QCheckBox *arinc429EngCheck() const { return m_a429EngCheck; }
    QCheckBox *mil1553TxRuleCheck() const { return m_m1553TxRuleCheck; }
    QCheckBox *monitorStopOnHitCheck() const { return m_monStopOnHitCheck; }
    QLabel *oversampleLabelForBus(ProtocolBusKind bus) const;

signals:
    void serialConfigChanged(const SerialDecoderConfig &cfg);
    void serialAutoThresholdRequested();
    void serialAutoBaudRequested();
    void serialFullRecordDecodeRequested();
    void serialFullRecordForceReparseRequested();
    void serialFullRecordCancelRequested();
    void exportResultsRequested(QWidget *anchor);

    void spiConfigChanged(const SpiDecoderConfig &cfg);
    void spiAutoThresholdRequested();

    void i2cConfigChanged(const I2cDecoderConfig &cfg);
    void canConfigChanged(const CanDecoderConfig &cfg);
    void arinc429ConfigChanged(const Arinc429DecoderConfig &cfg);
    void mil1553ConfigChanged(const Mil1553DecoderConfig &cfg);
    void busAutoThresholdRequested();

    // 示波模式异常监控抓捕信号
    void monitorToggleRequested(bool start);
    void monitorSimulateErrorRequested();
    void monitorReplayEventRequested(const QString &recordDir, ProtocolBusKind busKind);
    void monitorExportLogRequested();
    void monitorClearEventsRequested();

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void updateSerialFieldVisibility();
    void updateSpiFieldVisibility();
    void updateSummaryLabel();
    void updateCfgStackHeight();
    void emitSerialConfig();
    void emitSpiConfig();
    void emitI2cConfig();
    void emitCanConfig();
    void emitArinc429Config();
    void emitMil1553Config();
    void updateSplitterOrientation();
    void updateMonitorVisibility();
    void loadMonitorSettings();
    void saveMonitorSettings() const;

    bool m_updating = false;
    bool m_liveMode = true;
    bool m_recordReplay = false;
    ProtocolBusKind m_activeBus = ProtocolBusKind::Serial;
    double m_lastKnownSampleRate = 0.0;

    QLabel *m_summaryLabel = nullptr;
    QPushButton *m_toggleCfgBtn = nullptr;

    QSplitter *m_splitter = nullptr;
    QScrollArea *m_configScroll = nullptr;
    QStackedWidget *m_busStack = nullptr;
    QLabel *m_reservedPage = nullptr;
    QStackedWidget *m_cfgStack = nullptr;
    QStackedWidget *m_tableStack = nullptr;
    ProtocolPanel *m_liveTable = nullptr;
    ProtocolPanel *m_replayTable = nullptr;

    QWidget *m_serConfigBody = nullptr;
    QPushButton *m_serProtoBtns[4]{};
    int m_serProtoIndex = 0;
    QWidget *m_serDiffRowLabel = nullptr;
    QWidget *m_serDiffRow = nullptr;
    QPushButton *m_serDiffBtns[2]{};
    QComboBox *m_serChACombo = nullptr;
    QWidget *m_serChBLabel = nullptr;
    QWidget *m_serChBWrap = nullptr;
    QComboBox *m_serChBCombo = nullptr;
    QWidget *m_serRxCheckLabel = nullptr;
    QCheckBox *m_serRxEnableCheck = nullptr;
    QWidget *m_serRxChALabel = nullptr;
    QWidget *m_serRxChAWrap = nullptr;
    QComboBox *m_serRxChACombo = nullptr;
    QWidget *m_serRxChBLabel = nullptr;
    QWidget *m_serRxChBWrap = nullptr;
    QComboBox *m_serRxChBCombo = nullptr;
    QDoubleSpinBox *m_serThreshSpin = nullptr;
    QPushButton *m_serAutoThreshBtn = nullptr;
    QDoubleSpinBox *m_serHystSpin = nullptr;
    QCheckBox *m_serInvertCheck = nullptr;
    QComboBox *m_serBaudCombo = nullptr;
    QPushButton *m_serAutoBaudBtn = nullptr;
    QLabel *m_serOversampleLabel = nullptr;
    QComboBox *m_serDataBitsCombo = nullptr;
    QComboBox *m_serParityCombo = nullptr;
    QComboBox *m_serStopBitsCombo = nullptr;
    QComboBox *m_serOrderCombo = nullptr;
    QPushButton *m_serRadixBtns[4]{};
    int m_serRadixIndex = 0;
    QDoubleSpinBox *m_serGapSpin = nullptr;
    QCheckBox *m_serModbusCheck = nullptr;
    QCheckBox *m_serShowBusCheck = nullptr;
    QCheckBox *m_serShowThreshCheck = nullptr;
    QCheckBox *m_serShowDiffCheck = nullptr;

    // SPI 配置控件
    QWidget *m_spiConfigBody = nullptr;
    QComboBox *m_spiSclkCombo = nullptr;
    QComboBox *m_spiMosiCombo = nullptr;
    QComboBox *m_spiMisoCombo = nullptr;
    QComboBox *m_spiCsCombo = nullptr;
    int m_lastValidMosiCh = 1;
    int m_lastValidMisoCh = 2;
    QPushButton *m_spiModeBtns[4]{};
    int m_spiModeIndex = 0;
    QComboBox *m_spiWordBitsCombo = nullptr;
    QPushButton *m_spiBitOrderBtns[2]{};
    int m_spiBitOrderIndex = 1; // 0=LSB, 1=MSB
    QWidget *m_spiCsPolLabel = nullptr;
    QComboBox *m_spiCsPolCombo = nullptr;
    QWidget *m_spiIdleTimeoutLabel = nullptr;
    QDoubleSpinBox *m_spiIdleTimeoutSpin = nullptr;
    QDoubleSpinBox *m_spiThreshSpin = nullptr;
    QLabel *m_spiPerChHintLabel = nullptr;
    QPushButton *m_spiAutoThreshBtn = nullptr;
    QDoubleSpinBox *m_spiHystSpin = nullptr;
    QCheckBox *m_spiPerChCheck = nullptr;
    QWidget *m_spiPerChWrap = nullptr;
    QDoubleSpinBox *m_spiSclkThreshSpin = nullptr;
    QDoubleSpinBox *m_spiMosiThreshSpin = nullptr;
    QDoubleSpinBox *m_spiMisoThreshSpin = nullptr;
    QDoubleSpinBox *m_spiCsThreshSpin = nullptr;
    QPushButton *m_spiRadixBtns[4]{};
    int m_spiRadixIndex = 0;
    QCheckBox *m_spiShowBusCheck = nullptr;
    QCheckBox *m_spiShowThreshCheck = nullptr;
    QLabel *m_spiSignalInfoLabel = nullptr;

    // I²C 配置控件 (m_cfgStack index 2)
    QWidget *m_i2cConfigBody = nullptr;
    QComboBox *m_i2cSclCombo = nullptr;
    QComboBox *m_i2cSdaCombo = nullptr;
    QLabel *m_i2cOversampleLabel = nullptr;
    QDoubleSpinBox *m_i2cSclThreshSpin = nullptr;
    QDoubleSpinBox *m_i2cSdaThreshSpin = nullptr;
    QDoubleSpinBox *m_i2cHystSpin = nullptr;
    QCheckBox *m_i2cIncludeRwCheck = nullptr;
    QComboBox *m_i2cRadixCombo = nullptr;
    QCheckBox *m_i2cShowBusCheck = nullptr;
    QCheckBox *m_i2cShowThreshCheck = nullptr;

    // CAN 配置控件 (m_cfgStack index 3)
    QWidget *m_canConfigBody = nullptr;
    QCheckBox *m_canDiffCheck = nullptr;
    QComboBox *m_canChACombo = nullptr;
    QComboBox *m_canChBCombo = nullptr;
    QComboBox *m_canBitrateCombo = nullptr;
    QLabel *m_canOversampleLabel = nullptr;
    QDoubleSpinBox *m_canSamplePtSpin = nullptr;
    QDoubleSpinBox *m_canThreshSpin = nullptr;
    QDoubleSpinBox *m_canHystSpin = nullptr;
    QCheckBox *m_canInvertCheck = nullptr;
    QCheckBox *m_canDbcCheck = nullptr;
    QLineEdit *m_canDbcPathEdit = nullptr;
    QPushButton *m_canDbcBrowseBtn = nullptr;
    QComboBox *m_canRadixCombo = nullptr;
    QCheckBox *m_canShowBusCheck = nullptr;
    QCheckBox *m_canShowThreshCheck = nullptr;

    // ARINC 429 配置控件 (m_cfgStack index 4)
    QWidget *m_a429ConfigBody = nullptr;
    QCheckBox *m_a429DiffCheck = nullptr;
    QComboBox *m_a429ChACombo = nullptr;
    QComboBox *m_a429ChBCombo = nullptr;
    QComboBox *m_a429BitrateCombo = nullptr;
    QLabel *m_a429OversampleLabel = nullptr;
    QDoubleSpinBox *m_a429HighThreshSpin = nullptr;
    QDoubleSpinBox *m_a429LowThreshSpin = nullptr;
    QDoubleSpinBox *m_a429HystSpin = nullptr;
    QComboBox *m_a429ParityCombo = nullptr;
    QCheckBox *m_a429EngCheck = nullptr;
    QComboBox *m_a429RadixCombo = nullptr;
    QCheckBox *m_a429ShowBusCheck = nullptr;
    QCheckBox *m_a429ShowThreshCheck = nullptr;

    // MIL-STD-1553B 配置控件 (m_cfgStack index 5)
    QWidget *m_m1553ConfigBody = nullptr;
    QCheckBox *m_m1553DiffCheck = nullptr;
    QComboBox *m_m1553ChACombo = nullptr;
    QComboBox *m_m1553ChBCombo = nullptr;
    QComboBox *m_m1553BitrateCombo = nullptr;
    QLabel *m_m1553OversampleLabel = nullptr;
    QDoubleSpinBox *m_m1553HighThreshSpin = nullptr;
    QDoubleSpinBox *m_m1553LowThreshSpin = nullptr;
    QDoubleSpinBox *m_m1553HystSpin = nullptr;
    QCheckBox *m_m1553TxRuleCheck = nullptr;
    QComboBox *m_m1553RadixCombo = nullptr;
    QCheckBox *m_m1553ShowBusCheck = nullptr;
    QCheckBox *m_m1553ShowThreshCheck = nullptr;

    // 串口与 SPI 共用的全记录后台解码区
    QWidget *m_serReplayBox = nullptr;
    QPushButton *m_serFullDecodeBtn = nullptr;
    QPushButton *m_serForceReparseBtn = nullptr;
    QPushButton *m_serCancelFullBtn = nullptr;
    QPushButton *m_serExportBtn = nullptr;
    QProgressBar *m_serFullProgress = nullptr;
    QLabel *m_serFullStatus = nullptr;

    // 示波模式异常监控抓捕区（串口与 SPI 共用）
    QWidget *m_liveMonitorBox = nullptr;
    QPushButton *m_monToggleBtn = nullptr;
    QPushButton *m_monSimBtn = nullptr;
    QDoubleSpinBox *m_monPreSpin = nullptr;
    QDoubleSpinBox *m_monPostSpin = nullptr;
    QDoubleSpinBox *m_monCooldownSpin = nullptr;
    QSpinBox *m_monMaxEventsSpin = nullptr;
    QWidget *m_monSerialFilterWrap = nullptr;
    QCheckBox *m_monParityCheck = nullptr;
    QCheckBox *m_monFramingCheck = nullptr;
    QCheckBox *m_monBreakCheck = nullptr;
    QWidget *m_monSpiFilterWrap = nullptr;
    QCheckBox *m_monIncompleteCheck = nullptr;
    QCheckBox *m_monGlitchCheck = nullptr;
    QWidget *m_monGenericFilterWrap = nullptr;
    QCheckBox *m_monGenericErrCheck = nullptr;
    QCheckBox *m_monStopOnHitCheck = nullptr;
    QLineEdit *m_monHexEdit = nullptr;
    QCheckBox *m_monSaveAllChCheck = nullptr;
    QLineEdit *m_monDirEdit = nullptr;
    QPushButton *m_monBrowseDirBtn = nullptr;
    QPushButton *m_monOpenDirBtn = nullptr;
    QLabel *m_monStatsLabel = nullptr;
    QListWidget *m_monEventList = nullptr;
    QPushButton *m_monReplayBtn = nullptr;
    QPushButton *m_monExportBtn = nullptr;
    QPushButton *m_monClearBtn = nullptr;
    bool m_monRunning = false;
};

#endif // PROTOCOL_DOCK_WIDGET_H
