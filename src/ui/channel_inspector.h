#ifndef CHANNEL_INSPECTOR_H
#define CHANNEL_INSPECTOR_H

#include "frame_def.h"
#include "scope_dsp.h"
#include "waveformmodel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFrame>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <QVector>
#include <QWidget>

class QResizeEvent;
class QScrollArea;
class QVBoxLayout;

class ChannelSidebarWidget : public QWidget
{
    Q_OBJECT
public:
    explicit ChannelSidebarWidget(WaveformModel *model, QWidget *parent = nullptr);

    QTreeWidget *treeWidget() const { return m_tree; }
    QComboBox *rangeCombo() const { return m_rangeCombo; }
    QComboBox *probeCombo() const { return m_probeCombo; }
    QComboBox *unitCombo() const { return m_unitCombo; }
    QCheckBox *invertCheck() const { return m_invertCheck; }
    QPushButton *couplingButton(int idx) const { return (idx >= 0 && idx < 3) ? m_couplingBtns[idx] : nullptr; }
    QPushButton *impedanceButton(int idx) const { return (idx >= 0 && idx < 2) ? m_impBtns[idx] : nullptr; }
    QWidget *impedanceRowWidget() const { return m_impRow; }
    QFrame *coaxVerticalBox() const { return m_coaxBox; }
    QDoubleSpinBox *coaxVoltDivSpin() const { return m_coaxVoltDivSpin; }
    QDoubleSpinBox *coaxOffsetSpin() const { return m_coaxOffsetSpin; }
    int selectedChannel() const { return m_selectedCh; }
    int deviceChannelCount() const { return m_deviceChannelCount; }

    void setSelectedChannel(int ch);
    void setRunning(bool running);
    void setDeviceChannelCount(int count);
    void setDeviceRanges(uint8_t cardRange, uint16_t rangeMask);
    void setDeviceBoardCaps(const board_caps_t &caps);
    void resetToLegacyDevice(uint8_t cardRange, uint16_t rangeMask, int analogChannels);
    void syncFromModel();
    void syncChannelRow(int ch);
    void setPerChannelVerticalEnabled(bool enabled);
    void syncCoaxVertical(double vPerDiv, double offsetVal, const QString &unit = QStringLiteral("V"));

signals:
    void channelEnabledToggled(int ch, bool enabled);
    void channelRangeChanged(int ch, double rangeV);
    void channelCouplingChanged(int ch, CouplingMode coupling);
    void channelImpedanceChanged(int ch, bool imp50Ohm);
    void channelProbeChanged(int ch, double oldProbe, double newProbe, const QString &unit);
    void channelFrontendChanged(int ch);
    void channelDisplayVerticalChanged(int ch, double vPerDiv, double offsetVal);
    void coaxVerticalScaleChanged(double vPerDiv);
    void coaxVerticalOffsetChanged(double offsetVal);
    void channelSelected(int ch);

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    struct RangeChoice {
        double nominalV = 5.0;
        uint8_t rangeCode = 5;
        bool allow50Ohm = false;
    };

    struct ChannelCardUi {
        int ch = 0;
        QFrame *card = nullptr;
        QWidget *header = nullptr;
        QFrame *colorStripe = nullptr;
        QLabel *nameLbl = nullptr;
        QLabel *aliasLbl = nullptr;
        QLabel *scaleLbl = nullptr;
        QLabel *metaLbl = nullptr;
        QAbstractButton *toggleBtn = nullptr;
        QWidget *drawerHost = nullptr;
        QVBoxLayout *drawerLay = nullptr;
        bool styleInit = false;
        bool lastEnabled = false;
        bool lastSelected = false;
        QRgb lastColorRgba = 0;
    };

    struct GroupSectionUi {
        int startCh = 0;
        int endCh = 0;
        bool expanded = true;
        QFrame *wrap = nullptr;
        QPushButton *headerBtn = nullptr;
        QLabel *countLbl = nullptr;
        QPushButton *allOnBtn = nullptr;
        QPushButton *allOffBtn = nullptr;
        QWidget *body = nullptr;
        QVBoxLayout *bodyLay = nullptr;
    };

    void rebuildCards();
    void rebuildTreeRows();
    void updateCardVisual(int ch);
    void attachInspectorToCard(int ch, bool expand);
    void updateTreeFilter();
    void updateFilterCounts();
    void syncInspectorFromChannel();
    void applyProbeFromUi();
    void populateRangeChoices(bool filter50Ohm = false);
    void updateImpedanceRowVisibility();
    void enforce50OhmInterlock(int ch, bool emitSignals);
    QVector<RangeChoice> currentRangeChoices(bool filter50Ohm) const;
    QString channelSummaryText(int ch) const;
    QIcon colorSwatch(const QColor &color) const;

    WaveformModel *m_model = nullptr;
    int m_selectedCh = 0;
    bool m_inspectorExpanded = true;
    int m_deviceChannelCount = int(WD6522_CHANNEL_COUNT);
    bool m_running = false;
    bool m_showEnabledOnly = false;
    bool m_perChannelVertical = true;
    uint8_t m_cardRange = 0;
    uint16_t m_rangeMask = 0x003fu;
    bool m_hasBoardCaps = false;
    bool m_supports50Ohm = false;
    board_caps_t m_boardCaps{};
    bool m_syncing = false;

    QPushButton *m_allFilterBtn = nullptr;
    QPushButton *m_enabledFilterBtn = nullptr;
    QPushButton *m_clearAllBtn = nullptr;
    QFrame *m_coaxBox = nullptr;
    QDoubleSpinBox *m_coaxVoltDivSpin = nullptr;
    QDoubleSpinBox *m_coaxOffsetSpin = nullptr;
    QPushButton *m_coaxOffsetZeroBtn = nullptr;
    QScrollArea *m_cardsScroll = nullptr;
    QWidget *m_cardsContent = nullptr;
    QVBoxLayout *m_cardsLayout = nullptr;
    QVector<ChannelCardUi> m_cards;
    QVector<GroupSectionUi> m_groups;

    // 隐藏镜像树（保持与现有自动化测试和 treeWidget() 访问器完全兼容）
    QTreeWidget *m_tree = nullptr;

    QGroupBox *m_inspectorGroup = nullptr;
    QPushButton *m_colorBtn = nullptr;
    QLabel *m_chLabel = nullptr;
    QLineEdit *m_aliasEdit = nullptr;
    QComboBox *m_rangeCombo = nullptr;
    QPushButton *m_couplingBtns[3]{};
    QLabel *m_impLabel = nullptr;
    QWidget *m_impRow = nullptr;
    QPushButton *m_impBtns[2]{};
    QComboBox *m_probeCombo = nullptr;
    QComboBox *m_unitCombo = nullptr;
    QDoubleSpinBox *m_voltDivSpin = nullptr;
    QDoubleSpinBox *m_offsetSpin = nullptr;
    QPushButton *m_offsetZeroBtn = nullptr;
    QCheckBox *m_invertCheck = nullptr;
};

#endif // CHANNEL_INSPECTOR_H
