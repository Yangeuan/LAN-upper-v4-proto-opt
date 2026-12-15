#ifndef CHANNEL_QUICK_POPUP_H
#define CHANNEL_QUICK_POPUP_H

#include "scope_dsp.h"

#include <QColor>
#include <QFrame>
#include <QList>
#include <QPushButton>

class QButtonGroup;
class QCheckBox;
class QLabel;
class QLineEdit;
class SiDoubleSpinBox;
class WaveformModel;

class ChannelQuickPopup : public QFrame
{
    Q_OBJECT
public:
    explicit ChannelQuickPopup(QWidget *parent = nullptr);

    void openForChannel(WaveformModel *model, int ch, bool canChangeHardware,
                        const QRect &anchorGlobalRect);

signals:
    void channelModified(int ch);
    void disableChannelRequested(int ch);
    void openFullSidebarRequested(int ch);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void syncFromModel();

    WaveformModel *m_model = nullptr;
    int m_ch = 0;
    bool m_updating = false;
    QColor m_accent = QColor(0x38, 0xBD, 0xF8);

    QPushButton *m_colorBtn = nullptr;
    QLabel *m_titleLbl = nullptr;
    QLineEdit *m_aliasEdit = nullptr;
    SiDoubleSpinBox *m_vdivSpin = nullptr;
    SiDoubleSpinBox *m_voffSpin = nullptr;
    QButtonGroup *m_cplGroup = nullptr;
    QPushButton *m_cplBtns[3]{};
    QButtonGroup *m_probeGroup = nullptr;
    QPushButton *m_probeBtns[3]{};
    QCheckBox *m_invertCheck = nullptr;
    QCheckBox *m_bw20mCheck = nullptr;
    QPushButton *m_disableBtn = nullptr;
};

class AddChannelQuickPopup : public QFrame
{
    Q_OBJECT
public:
    explicit AddChannelQuickPopup(QWidget *parent = nullptr);

    void openForModel(WaveformModel *model, int maxChannels,
                      quint32 plotMask, bool canEnableNew,
                      const QRect &anchorGlobalRect);

signals:
    void toggleChannelRequested(int ch, bool enable);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QWidget *m_gridHost = nullptr;
};

#endif // CHANNEL_QUICK_POPUP_H
