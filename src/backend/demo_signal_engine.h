#ifndef DEMO_SIGNAL_ENGINE_H
#define DEMO_SIGNAL_ENGINE_H

#include <QObject>
#include <QTimer>
#include <QVector>
#include <cstdint>

class WaveformModel;

// ============================================================================
// Built-in Mixed-Signal Demo Generator (Zero-Hardware Flagship Showcase)
// Synthesizes 8 live channels at 30 FPS with realistic thermal Gaussian noise,
// occasional metastable glitch pulses (showcasing DPO Digital Phosphor grading),
// DC-DC switching ripple, and live industrial/avionics protocol frames:
//   CH0: 10 kHz Analog Carrier + 3rd Harmonic + Thermal Noise + Rare Glitch
//   CH1: 3.3V DC-DC Switching Ripple (50 kHz + Damped Ringing)
//   CH2: UART Modbus RTU (115200 8N1: Read Holding Regs 0x0103...)
//   CH3: I2C SCL (100 kHz)
//   CH4: I2C SDA (100 kHz, Slave 0x48 Temp Sensor Read)
//   CH5: CAN 2.0A (250 kbps, ID 0x123 & 0x245)
//   CH6: ARINC 429 (100 kbps Bipolar RZ, L203 Altitude & L210 Airspeed)
//   CH7: MIL-STD-1553B (1 Mbps Manchester II, BC->RT3 Transaction)
// ============================================================================
class DemoSignalEngine : public QObject
{
    Q_OBJECT
public:
    explicit DemoSignalEngine(WaveformModel *model, QObject *parent = nullptr);

    bool isActive() const { return m_active; }
    bool isStreaming() const { return m_timer.isActive(); }

    void activate(double sampleRateHz = 2000000.0);
    void deactivate();

    void startStream(bool singleShot = false);
    void stopStream();
    void setSampleRateHz(double rateHz);
    double sampleRateHz() const { return m_sampleRateHz; }

    quint64 frameCounter() const { return m_frameSeq; }

signals:
    void demoFrameDelivered(quint32 chMask, quint64 firstPoint, quint64 totalPoints, quint16 chunkPoints);
    void demoStateChanged(bool active, bool streaming);

private slots:
    void onTick();

private:
    void configureDemoChannelDefaults();
    double nextGaussian();

    WaveformModel *m_model = nullptr;
    QTimer m_timer;
    bool m_active = false;
    bool m_singleShot = false;
    double m_sampleRateHz = 2000000.0;
    quint64 m_cursorPoints = 0;
    quint64 m_frameSeq = 0;
    quint32 m_prngState = 0x9E3779B9u;

    // Pre-synthesized protocol pattern loops (resampled or replayed cleanly)
    double m_cachedProtoRate = 0.0;
    QVector<double> m_modbusLoop;
    QVector<double> m_i2cSclLoop;
    QVector<double> m_i2cSdaLoop;
    QVector<double> m_canLoop;
    QVector<double> m_a429Loop;
    QVector<double> m_m1553Loop;
    void ensureProtocolLoops(double sampleRateHz);
};

#endif // DEMO_SIGNAL_ENGINE_H
