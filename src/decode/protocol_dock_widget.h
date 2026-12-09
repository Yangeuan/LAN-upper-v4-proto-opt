#ifndef PROTOCOL_DOCK_WIDGET_H
#define PROTOCOL_DOCK_WIDGET_H

#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QScrollArea>
#include <QWidget>

class ProtocolPanel;
class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QResizeEvent;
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
    void setFullDecodeProgress(bool running, int percent, const QString &text = QString());

    ProtocolPanel *liveProtocolPanel() const { return m_liveTable; }
    ProtocolPanel *replayProtocolPanel() const { return m_replayTable; }

    // 测试与 UI 检查访问器
    QPushButton *serialProtocolButton(int idx) const { return (idx >= 0 && idx < 4) ? m_serProtoBtns[idx] : nullptr; }
    QPushButton *serialDiffButton(int idx) const { return (idx >= 0 && idx < 2) ? m_serDiffBtns[idx] : nullptr; }
    QPushButton *serialFullDecodeButton() const { return m_serFullDecodeBtn; }
    QPushButton *toggleConfigButton() const { return m_toggleCfgBtn; }
    QWidget *configScrollArea() const { return m_configScroll; }
    QWidget *replayBox() const { return m_serReplayBox; }
    QSplitter *splitter() const { return m_splitter; }

signals:
    void serialConfigChanged(const SerialDecoderConfig &cfg);
    void serialAutoThresholdRequested();
    void serialAutoBaudRequested();
    void serialFullRecordDecodeRequested();
    void serialFullRecordCancelRequested();

    void spiConfigChanged(const SpiDecoderConfig &cfg);
    void spiAutoThresholdRequested();

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void updateSerialFieldVisibility();
    void updateSpiFieldVisibility();
    void updateSummaryLabel();
    void updateCfgStackHeight();
    void emitSerialConfig();
    void emitSpiConfig();
    void updateSplitterOrientation();

    bool m_updating = false;
    bool m_liveMode = true;
    bool m_recordReplay = false;
    ProtocolBusKind m_activeBus = ProtocolBusKind::Serial;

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

    // 串口与 SPI 共用的全记录后台解码区
    QWidget *m_serReplayBox = nullptr;
    QPushButton *m_serFullDecodeBtn = nullptr;
    QPushButton *m_serCancelFullBtn = nullptr;
    QProgressBar *m_serFullProgress = nullptr;
    QLabel *m_serFullStatus = nullptr;
};

#endif // PROTOCOL_DOCK_WIDGET_H
