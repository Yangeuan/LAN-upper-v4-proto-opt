#ifndef VOLTAGECONVERTER_H
#define VOLTAGECONVERTER_H

#include <QtGlobal>
#include <vector>
#include <cmath>

// ============================================================================
// Convert signed raw ADC codes using the physical WD6522 full-scale range.
// ============================================================================
class VoltageConverter
{
public:
    static double nominalRangeForCode(uint8_t code)
    {
        static const double ranges[] = {
            0.0,
            0.3125, 0.625, 1.25, 2.5, 5.0, 10.0, 20.0, 40.0,
            0.1, 0.2, 0.5, 1.0
        };
        return code <= 12 ? ranges[code] : 0.0;
    }

    // 换算系数：V = adc * k + off
    //   k   = 有效量程 × 回放倍率 / 32768.0，实时倍率固定为 1
    //   off = offset（零偏，默认 0）
    static double effectiveRange(double nominalRange, uint8_t cardRange)
    {
        static const double ranges10V[] = {0.3125, 0.625, 1.25, 2.5, 5.0, 10.0};
        static const double fullScale10V[] = {0.375, 0.75, 1.5, 3.0, 6.0, 12.0};
        static const double ranges40V[] = {1.25, 2.5, 5.0, 10.0, 20.0, 40.0};
        static const double fullScale40V[] = {1.459, 2.918, 5.835, 11.67, 23.341, 46.683};
        static const double ranges7104[] = {0.1, 0.2, 0.5, 1.0, 2.5, 5.0, 10.0, 20.0, 40.0};
        static const double fullScale7104[] = {0.1746, 0.3483, 0.6197, 1.2376, 3.105, 6.5789, 12.3938, 24.7525, 49.2958};

        const double *ranges = ranges40V;
        const double *fullScale = fullScale40V;
        int count = 6;
        if (cardRange == 0) {
            ranges = ranges10V;
            fullScale = fullScale10V;
        } else if (cardRange == 2) {
            ranges = ranges7104;
            fullScale = fullScale7104;
            count = 9;
        }
        for (int i = 0; i < count; ++i)
            if (std::fabs(nominalRange - ranges[i]) < ranges[i] * 0.01)
                return fullScale[i];
        return nominalRange;
    }

    // Probe attenuation increases the voltage at the probe tip relative to the ADC input.
    static double makeK(double nominalRange, double probe, uint8_t cardRange = 0)
    {
        const double multiplier = probe > 0.0 ? probe : 1.0;
        return effectiveRange(nominalRange, cardRange) * multiplier / 32768.0;
    }

    // 批量：raw -> voltage(float)。一次循环，无临时对象。
    static void convertBatch(const qint16 *raw, float *out, int count,
                             float k, float off)
    {
        for (int i = 0; i < count; ++i) {
            out[i] = (float)raw[i] * k + off;
        }
    }

    // 批量：raw -> 屏幕 Y（跳过电压中间量，一步到位，极致路径用）。
    //   y = centerY - (raw*k + off) * voltToPixel
    static void convertToYBatch(const qint16 *raw, float *yOut, int count,
                                float k, float off, float voltToPixel, float centerY)
    {
        for (int i = 0; i < count; ++i) {
            float v = (float)raw[i] * k + off;
            yOut[i] = centerY - v * voltToPixel;
        }
    }
};

// ============================================================================
// DisplayCache  —  每通道显示缓存（换算结果，UI 线程只读）
//   voltage: 换算后的电压(float)，供测量/光标读数
//   yPos   : 预计算的屏幕 Y（垂直档位不变时复用，档位变了让 dirty 重算）
// ============================================================================
struct DisplayCache
{
    std::vector<float> voltage;
    std::vector<float> yPos;
    bool   valid = false;
    bool   yValid = false;
    quint64 sourceSeq = 0;   // 对应生产者 totalWritten 快照，用于增量判断
    float  k = 0.0f;
    float  off = 0.0f;

    void ensureSize(int n) {
        if ((int)voltage.size() != n) voltage.resize(n);
        if ((int)yPos.size()   != n) yPos.resize(n);
    }
};

#endif // VOLTAGECONVERTER_H
