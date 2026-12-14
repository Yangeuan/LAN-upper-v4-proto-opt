#ifndef PROTOCOL_PANEL_H
#define PROTOCOL_PANEL_H

#include "bus_protocol_decoders.h"
#include "serial_decoder.h"
#include "spi_decoder.h"

#include <QAbstractTableModel>
#include <QCheckBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTableView>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <atomic>
#include <functional>
#include <memory>

class ProtocolTableModel : public QAbstractTableModel
{
    Q_OBJECT
public:
    static constexpr int kMaxDisplayRows  = 50000000; // 安全低于 Qt5 QTableView 32 位像素高度上限
    static constexpr int kMaxFilteredRows = 2000000;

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
    void setBusDataAndFilter(ProtocolBusKind bus,
                             const BusDecodeResult &result,
                             bool errorsOnly,
                             const QString &filterText);

    // 异步筛选准备（绑定数据与配置，清空/保留映射等待异步结果到达）
    void setDataIdentity(const SerialDecoderConfig &cfg,
                         const SerialDecodeResult &result,
                         bool packetView,
                         int busFilter,
                         bool errorsOnly);
    void setSpiDataIdentity(const SpiDecoderConfig &cfg,
                            const SpiDecodeResult &result,
                            bool packetView,
                            bool errorsOnly);
    void setBusDataIdentity(ProtocolBusKind bus,
                            const BusDecodeResult &result,
                            bool errorsOnly);
    void applyFilteredIndices(QVector<quint64> &&indices, bool truncated);

    // 后台流式解码期间增量追加行（beginInsertRows，零模型重置、零滚动跳动）
    void refreshStreamingCounts();

    void setBaseEpochNs(qint64 epochNs = -1);
    void refreshDisplayTimeZone();

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;

    int sourceIndexAtRow(int row) const;
    quint64 sourceIndex64AtRow(int row) const;
    quint64 totalSourceCount() const;
    bool isIdentityMode() const { return m_useIdentityMap; }
    bool isFiltered() const { return !m_useIdentityMap; }
    const QVector<quint64> &visibleIndices() const { return m_visibleIndices; }
    bool isDisplayCapped() const;
    bool isFilterTruncated() const { return m_filterTruncated; }

    int findRowForFrame(int frameIndex) const;
    int findRowForSpiWord(int wordIndex) const;
    int findRowForBusFrame(int frameIndex) const;
    bool packetView() const { return m_packetView; }
    ProtocolBusKind busKind() const { return m_busKind; }
    const SerialDecodeResult &result() const { return m_result; }
    const SerialDecoderConfig &config() const { return m_cfg; }
    const SpiDecodeResult &spiResult() const { return m_spiResult; }
    const SpiDecoderConfig &spiConfig() const { return m_spiCfg; }
    const BusDecodeResult &busResult() const { return m_busResult; }
    bool rowMatchesFilter(int row, const QString &needle) const;

private:
    QString cellText(int row, int col) const;
    QString spiCellText(int row, int col) const;
    QString busCellText(int row, int col) const;
    QString formatSpiTxDataAt(quint64 txIdx, bool isMosi) const;
    QString formatSpiTxAsciiAt(quint64 txIdx) const;

    ProtocolBusKind m_busKind = ProtocolBusKind::Serial;
    SerialDecoderConfig m_cfg;
    SerialDecodeResult m_result;
    SpiDecoderConfig m_spiCfg;
    SpiDecodeResult m_spiResult;
    BusDecodeResult m_busResult;
    bool m_packetView = true;
    int m_busFilter = 0;
    bool m_errorsOnly = false;
    qint64 m_baseEpochNs = -1;

    bool m_useIdentityMap = true;
    int m_identityRowCount = 0;
    bool m_filterTruncated = false;
    QVector<quint64> m_visibleIndices;
};

class QMenu;

class ProtocolPanel : public QWidget
{
    Q_OBJECT
public:
    explicit ProtocolPanel(QWidget *parent = nullptr);
    ~ProtocolPanel() override;

    void setDecodeResult(const SerialDecoderConfig &cfg, const SerialDecodeResult &result);
    void selectFrame(int frameIndex);
    const SerialDecodeResult &result() const { return m_model.result(); }
    QTableView *tableView() const { return m_table; }
    int rowCount() const { return m_model.rowCount(); }

    void setSpiDecodeResult(const SpiDecoderConfig &cfg, const SpiDecodeResult &result);
    void selectSpiWord(int wordIndex);
    const SpiDecodeResult &spiResult() const { return m_model.spiResult(); }
    void setBusDecodeResult(ProtocolBusKind bus, bool enabled, const BusDecodeResult &result);
    void selectBusFrame(int frameIndex);
    const BusDecodeResult &busResult() const { return m_model.busResult(); }
    ProtocolBusKind activeBus() const { return m_activeBus; }
    void setActiveBusMode(ProtocolBusKind bus);
    void setBaseEpochNs(qint64 epochNs = -1);
    void refreshDisplayTimeZone();

    // 供控制器在后台流式解码期间低频（~5 Hz）增量刷新行数与摘要条
    void refreshStreamingProgress(const QString &statusNote = QString());

    void setPacketView(bool packetView);
    bool isPacketView() const { return m_packetView; }
    void setErrorsOnly(bool errorsOnly);
    bool isErrorsOnly() const;
    bool hasExportableData() const;
    void showExportMenu(QWidget *anchor = nullptr);

    bool exportCsvToFile(const QString &filePath,
                         QString *errOut = nullptr,
                         const std::atomic_bool *cancel = nullptr,
                         const std::function<void(int percent)> &onProgress = nullptr) const;
    bool exportFilteredCsvToFile(const QString &filePath,
                                 QString *errOut = nullptr,
                                 const std::atomic_bool *cancel = nullptr,
                                 const std::function<void(int percent)> &onProgress = nullptr) const;
    bool exportErrorsCsvToFile(const QString &filePath,
                               QString *errOut = nullptr,
                               const std::atomic_bool *cancel = nullptr,
                               const std::function<void(int percent)> &onProgress = nullptr) const;
    bool exportReportToFile(const QString &filePath,
                            QString *errOut = nullptr) const;

signals:
    void jumpToTimeRangeRequested(double startTimeMs, double endTimeMs, int frameIndex);

private:
    void rebuildTable();
    void startAsyncFilter(quint64 jobId, const QString &filterText);
    void updateSummaryText(const QString &overrideStatus = QString());
    void applyColumnSizing();
    void updateToolbarForBus();
    void updateColumnVisibility();
    void emitJumpForRow(int row);
    void exportCsv();
    void exportFilteredCsv();
    void exportErrorsCsv();
    void exportReportTxt();
    void refreshExportMenuState();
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
    QMenu *m_exportMenu = nullptr;
    QAction *m_actExportAll = nullptr;
    QAction *m_actExportFiltered = nullptr;
    QAction *m_actExportErrors = nullptr;
    QAction *m_actExportReport = nullptr;
    QTableView *m_table = nullptr;
    ProtocolTableModel m_model;

    ProtocolBusKind m_activeBus = ProtocolBusKind::Serial;
    bool m_packetView = true;
    int m_busFilter = 0; // 0=全部, 1=TX(bus 0), 2=RX(bus 1)
    SerialDecoderConfig m_cfg;
    SpiDecoderConfig m_spiCfg;
    bool m_busEnabled = false;
    qint64 m_baseEpochNs = -1;
    bool m_syncing = false;
    bool m_lastSizedPacketView = true;
    ProtocolBusKind m_lastSizedBus = ProtocolBusKind::Serial;

    QTimer m_searchDebounceTimer;
    quint64 m_filterJobId = 0;
    std::shared_ptr<std::atomic_bool> m_filterCancel;
    bool m_filteringInFlight = false;
};

#endif // PROTOCOL_PANEL_H
