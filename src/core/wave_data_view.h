#ifndef WAVE_DATA_VIEW_H
#define WAVE_DATA_VIEW_H

#include <QHash>
#include <QList>
#include <QString>
#include <QVector>
#include <QtGlobal>

class WaveformModel;
class WaveformWidget;

namespace WaveDataView {

struct ChannelWindow {
    bool ok = false;
    bool overviewTooCoarse = false;
    bool fullStaticBuffer = false;
    bool isRecordReplay = false;
    double sampleRate = 0.0;
    double baseTimeMs = 0.0;
    quint64 firstPoint = 0;
    quint64 endPoint = 0;
    QHash<int, QVector<double>> channels;
    QString note;
};

struct DiffTraceSlice {
    double firstIdxExact = 0.0;
    double spanPts = 0.0;
    QVector<double> values;
};

/**
 * @brief 统一提取实时流(indexed/linear ring)、定长预览、定长完成、离线文件(.bin/.csv/.raw/分段)或 SMB 长记录中的多路物理电压样本。
 */
ChannelWindow extractChannels(const WaveformModel *model,
                              const WaveformWidget *plot,
                              const QList<int> &chList,
                              int padSamples,
                              int maxSamples = 262144,
                              bool preferFullStatic = false);

/**
 * @brief 统一提取当前可见波形窗口的 (chA - chB) 物理电压差分切片，供示波器叠加绘线。
 */
QVector<DiffTraceSlice> extractVisibleDiff(const WaveformModel *model,
                                           const WaveformWidget *plot,
                                           int chA,
                                           int chB,
                                           double winEndMs,
                                           double winSpanMs);

} // namespace WaveDataView

#endif // WAVE_DATA_VIEW_H
