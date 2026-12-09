#ifndef PROTOCOL_PANEL_H
#define PROTOCOL_PANEL_H

#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QAbstractTableModel>
#include <QCheckBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTableView>
#include <QVector>
#include <QWidget>

class ProtocolTableModel : public QAbstractTableModel
{
    Q_OBJECT
public:
    explicit ProtocolTableModel(QObject *parent = nullptr);

    void setDataAndFilter(const SerialDecoderConfig &cfg,
                          const SerialDecodeResult &result,
                          bool packetView,
                          int busFilter,
                          bool errorsOnly,
                          const QString &filterText);
    void setSpiDataAndFilter(const SpiDecoderConfig &cfg,
                             const SpiDecodeResult &result,
                             bool packetView,
                             bool errorsOnly,
                             const QString &filterText);
    void setBaseEpochNs(qint64 epochNs = -1);
    void refreshDisplayTimeZone();

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

    int sourceIndexAtRow(int row) const;
    int findRowForFrame(int frameIndex) const;
    int findRowForSpiWord(int wordIndex) const;
    bool packetView() const { return m_packetView; }
    ProtocolBusKind busKind() const { return m_busKind; }
    const SerialDecodeResult &result() const { return m_result; }
    const SerialDecoderConfig &config() const { return m_cfg; }
    const SpiDecodeResult &spiResult() const { return m_spiResult; }
    const SpiDecoderConfig &spiConfig() const { return m_spiCfg; }
    bool rowMatchesFilter(int row, const QString &needle) const;

private:
    QString cellText(int row, int col) const;
    QString spiCellText(int row, int col) const;
    QString formatSpiTxData(const SpiDecodedTransaction &tx, bool isMosi) const;
    QString formatSpiTxAscii(const SpiDecodedTransaction &tx) const;

    ProtocolBusKind m_busKind = ProtocolBusKind::Serial;
    SerialDecoderConfig m_cfg;
    SerialDecodeResult m_result;
    SpiDecoderConfig m_spiCfg;
    SpiDecodeResult m_spiResult;
    bool m_packetView = true;
    int m_busFilter = 0;
    bool m_errorsOnly = false;
    qint64 m_baseEpochNs = -1;
    QVector<int> m_visibleIndices;
};

class ProtocolPanel : public QWidget
{
    Q_OBJECT
public:
    explicit ProtocolPanel(QWidget *parent = nullptr);

    void setDecodeResult(const SerialDecoderConfig &cfg, const SerialDecodeResult &result);
    void selectFrame(int frameIndex);
    const SerialDecodeResult &result() const { return m_model.result(); }
    QTableView *tableView() const { return m_table; }
    int rowCount() const { return m_model.rowCount(); }

    void setSpiDecodeResult(const SpiDecoderConfig &cfg, const SpiDecodeResult &result);
    void selectSpiWord(int wordIndex);
    const SpiDecodeResult &spiResult() const { return m_model.spiResult(); }
    ProtocolBusKind activeBus() const { return m_activeBus; }
    void setActiveBusMode(ProtocolBusKind bus);
    void setBaseEpochNs(qint64 epochNs = -1);
    void refreshDisplayTimeZone();

    void setPacketView(bool packetView);
    bool isPacketView() const { return m_packetView; }
    bool exportCsvToFile(const QString &filePath, QString *errOut = nullptr) const;

signals:
    void jumpToTimeRangeRequested(double startTimeMs, double endTimeMs, int frameIndex);

private:
    void rebuildTable();
    void applyColumnSizing();
    void updateToolbarForBus();
    void updateColumnVisibility();
    void emitJumpForRow(int row);
    void exportCsv();
    void stepSearch(int direction);

    QPushButton *m_viewModeBtns[2]{}; // 0=按报文/按事务, 1=按字节/按字
    QWidget *m_busFilterWrap = nullptr;
    QPushButton *m_busFilterBtns[3]{}; // 0=全部, 1=TX, 2=RX
    QCheckBox *m_errorsOnlyCheck = nullptr;
    QLineEdit *m_searchEdit = nullptr;
    QPushButton *m_searchPrevBtn = nullptr;
    QPushButton *m_searchNextBtn = nullptr;
    QLabel *m_summaryLabel = nullptr;
    QPushButton *m_exportBtn = nullptr;
    QTableView *m_table = nullptr;
    ProtocolTableModel m_model;

    ProtocolBusKind m_activeBus = ProtocolBusKind::Serial;
    bool m_packetView = true;
    int m_busFilter = 0; // 0=全部, 1=TX(bus 0), 2=RX(bus 1)
    SerialDecoderConfig m_cfg;
    SpiDecoderConfig m_spiCfg;
    qint64 m_baseEpochNs = -1;
    bool m_syncing = false;
    bool m_lastSizedPacketView = true;
    ProtocolBusKind m_lastSizedBus = ProtocolBusKind::Serial;
};

#endif // PROTOCOL_PANEL_H
