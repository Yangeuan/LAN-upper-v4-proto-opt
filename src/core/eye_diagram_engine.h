#pragma once

#include <QPointF>
#include <QString>
#include <QVector>
#include <limits>

struct EyeDiagramConfig {
    enum ClockMode { SoftwarePllCdr, ExternalClock };
    enum Edge { Rising, Falling, Both };

    int sourceChannel = 0;
    bool differential = false;
    int diffNegChannel = 1;
    ClockMode clockMode = SoftwarePllCdr;
    int extClockChannel = 2;
    Edge extClockEdge = Rising;
    double extClockThresholdV = 0.0;
    bool autoBitRate = false;
    double nominalBitRateHz = 10e6;
    double pllBandwidthRatio = 0.02;
    double uiSpan = 2.0;
    int histWidth = 320;
    int histHeight = 200;
    int maxTraces = 2000;
    bool maskEnabled = false;
    double maskHalfWidthUi = 0.20;
    double maskHalfHeightV = 0.35;
    double maskAutoRatio = 0.0; // Positive values specify half-height as a fraction of level swing.
    double maskCenterV = std::numeric_limits<double>::quiet_NaN();
};

struct EyeDiagramResult {
    QString error;
    int histWidth = 0, histHeight = 0;
    double uiSpan = 0;
    QVector<quint32> histogram; // Row zero is vMax. The central eye is at uiSpan / 2.
    quint32 maxHitCount = 0;
    int totalTraces = 0;
    double recoveredBitRateHz = 0, vMin = 0, vMax = 0;
    double levelLow = 0, levelHigh = 0, crossingLevelV = 0;
    double eyeHeightV = 0, eyeWidthUi = 0, eyeWidthSec = 0;
    double crossingPct = 0, jitterPkPkSec = 0, jitterRmsSec = 0;
    double qFactor = 0, snrDb = 0;
    bool maskEnabled = false;
    QVector<QPointF> maskPolygonUiV;
    quint64 maskViolations = 0;
    bool maskPass = true;
};

namespace EyeDiagramEngine {
EyeDiagramResult analyze(const QVector<double> &sig, double sampleRateHz, const EyeDiagramConfig &cfg,
                         const QVector<double> *negSig = nullptr, const QVector<double> *extClkSig = nullptr);
QVector<QPointF> computeHexMask(const EyeDiagramConfig &cfg, double levelLow, double levelHigh);
bool pointInHexMask(const QPointF &point, const QVector<QPointF> &polygon);
}
