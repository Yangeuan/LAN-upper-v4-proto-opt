#ifndef FFT_PANEL_H
#define FFT_PANEL_H

#include "scope_dsp.h"

#include <QFutureWatcher>
#include <QPixmap>
#include <QPoint>
#include <QSize>
#include <QWidget>
#include <functional>

class WaveformModel;

class FftPanel : public QWidget
{
    Q_OBJECT
public:
    using SampleProvider = std::function<QVector<double>(int ch, int maxPoints,
                                                        double *outRate, QString *outHint)>;

    explicit FftPanel(WaveformModel *model, QWidget *parent = nullptr);
    ~FftPanel() override;

    void setModel(WaveformModel *model) { m_model = model; m_lastFftDataVersion = ~quint64(0); m_spectrumCacheValid = false; refreshSpectrum(); }
    void setConfig(const FftConfig &cfg);
    void setAutoHideWhenDisabled(bool on);
    bool autoHideWhenDisabled() const { return m_autoHideWhenDisabled; }
    void setSampleProvider(SampleProvider provider);
    void setPowerQualityEnabled(bool enabled);
    const QColor &traceColor() const { return m_traceColor; }
    const FftResult &result() const { return m_result; }
    void refreshSpectrum();

signals:
    void frequencyRangeChanged(double startHz, double stopHz);
    void powerQualityUpdated(const ScopeMeasureResult &result, const QString &source,
                             const QString &unit, double rate);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

private:
    struct FftAsyncOutput {
        quint64 generation = 0;
        FftResult result;
        QString emptyHint;
        bool hasPowerQuality = false;
        ScopeMeasureResult powerMetrics;
        QString sourceLabel;
        QString unit;
        double rate = 0.0;
    };

    QRect spectrumRect() const;
    QPair<double, double> visibleFrequencyRange() const;
    void changeFrequencyRange(double startHz, double stopHz);
    void onFftFinished();
    void rebuildSpectrumCache(const QRect &r, qreal dpr);

    WaveformModel *m_model = nullptr;
    FftConfig m_config;
    FftResult m_result;
    QColor m_traceColor = QColor("#00E5FF");
    QString m_sourceLabel = QStringLiteral("CH0");
    QString m_emptyHint;
    QPoint m_hoverPos{-1, -1};
    bool m_autoHideWhenDisabled = true;
    bool m_powerQualityEnabled = false;
    SampleProvider m_sampleProvider;
    QFutureWatcher<FftAsyncOutput> m_fftWatcher;
    quint64 m_fftGeneration = 0;
    bool m_fftInFlight = false;
    bool m_fftPending = false;

    QPixmap m_spectrumCache;
    QSize m_spectrumCacheSize;
    qreal m_spectrumCacheDpr = 1.0;
    bool m_spectrumCacheValid = false;

    quint64 m_lastFftDataVersion = ~quint64(0);
    int m_lastFftSourceCh = -1;
    int m_lastFftWindow = -1;
    bool m_lastFftUnitDbv = true;
    int m_lastFftPoints = -1;
    bool m_lastFftPowerQ = false;
    int m_lastFftProcMode = -1;
};

#endif // FFT_PANEL_H
