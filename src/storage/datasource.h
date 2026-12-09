#ifndef DATASOURCE_H
#define DATASOURCE_H

#include "protocol.h"

#include <QFile>
#include <QObject>
#include <QString>
#include <QVector>
#include <array>

struct CsvReplayChannel {
    int channelIndex = 0;
    QString alias;
    QString unit = QStringLiteral("V");
    QVector<double> values;
};

struct CsvReplayData {
    double sampleRate = 0.0;
    bool hasTimeAxis = false;
    bool hasTrigger = false;
    qint64 triggerPoint = 0;
    bool truncated = false;
    QVector<CsvReplayChannel> channels;
};

struct RawReplayData {
    double sampleRate = 500000.0;
    uint8_t cardRange = 0;
    quint32 channelMask = 0;
    quint32 pointCount = 0;
    std::array<double, WD_MAX_CH> rangeVpp{};
    QVector<QVector<qint16>> channels;
    bool truncated = false;
};

CsvReplayData loadCsvWaveform(const QString &path, QString *errOut = nullptr);
RawReplayData loadRawWaveform(const QString &path, QString *errOut = nullptr);

/**
 * @brief 上位机导出波形的文件读取器，支持本地和网络路径。
 */
class SmbFileDataSource : public QObject
{
    Q_OBJECT
public:
    explicit SmbFileDataSource(QObject *parent = nullptr);

    /**
     * @brief 打开上位机导出的 .bin 回放文件。
     * @param path 文件路径。
     * @param err 错误信息。
     * @return 是否成功。
     */
    bool open(const QString &path, QString *err = nullptr);

    /**
     * @brief 获取文件头。
     * @return 文件头。
     */
    WdFileHdr header() const;

    /**
     * @brief 读取指定通道数据。
     * @param ch 通道号。
     * @param err 错误信息。
     * @return int16 原始字节。
     */
    QByteArray readChannelData(int ch, QString *err = nullptr);

    /**
     * @brief 获取文件路径。
     * @return 文件路径。
     */
    QString filePath() const;

    /**
     * @brief 获取文件大小。
     * @return 字节数。
     */
    qint64 fileSize() const;

private:
    QFile m_file;
    WdFileHdr m_header;
    bool m_valid = false;
};

#endif // DATASOURCE_H
