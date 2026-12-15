#include "demo_signal_engine.h"

#include "bus_protocol_decoders.h"
#include "serial_decoder.h"
#include "voltageconverter.h"
#include "waveformmodel.h"

#include <QtMath>
#include <algorithm>
#include <cmath>

namespace {

void appendUartByte(QVector<double> &dst, quint8 byte, double spb, double hiV = 3.3, double loV = 0.0)
{
    auto pushSpan = [&](double bits, double v) {
        const int n = qMax(1, qRound(bits * spb));
        for (int i = 0; i < n; ++i) dst.append(v);
    };
    pushSpan(1.0, loV); // Start
    for (int b = 0; b < 8; ++b)
        pushSpan(1.0, ((byte >> b) & 1u) ? hiV : loV);
    pushSpan(1.5, hiV); // Stop
}

} // namespace

DemoSignalEngine::DemoSignalEngine(WaveformModel *model, QObject *parent)
    : QObject(parent)
    , m_model(model)
{
    m_timer.setInterval(33); // ~30 FPS fluid phosphor refresh
    connect(&m_timer, &QTimer::timeout, this, &DemoSignalEngine::onTick);
}

double DemoSignalEngine::nextGaussian()
{
    // Fast xorshift32 + Box-Muller-like 4-uniform sum (zero std::random overhead)
    auto nextU01 = [this]() -> double {
        quint32 x = m_prngState;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        m_prngState = x;
        return double(x & 0x00FFFFFFu) / double(0x01000000u);
    };
    return (nextU01() + nextU01() + nextU01() - 1.5) * 1.41421356;
}

void DemoSignalEngine::configureDemoChannelDefaults()
{
    if (!m_model) return;
    struct ChPreset {
        const char *alias;
        double rangeV;
        double vdiv;
        double voff;
        bool enableDefault;
    };
    static const ChPreset kPresets[8] = {
        {"模拟载波 10kHz", 5.0,  1.5,  2.1,  true},
        {"电源纹波 50kHz", 5.0,  1.0, -1.6,  true},
        {"Modbus RTU",     5.0,  2.0, -5.8,  false},
        {"I2C SCL",        5.0,  2.0,  2.0,  false},
        {"I2C SDA",        5.0,  2.0,  0.0,  false},
        {"CAN 250k",       5.0,  2.0, -2.0,  false},
        {"ARINC 429",     10.0,  5.0,  0.0,  false},
        {"1553B 1Mbps",   10.0,  5.0,  0.0,  false}
    };

    for (int ch = 0; ch < qMin(8, m_model->numChannels()); ++ch) {
        auto &cd = m_model->channelWritable(ch);
        cd.alias = QString::fromUtf8(kPresets[ch].alias);
        cd.rangeVpp = kPresets[ch].rangeV;
        cd.configuredRangeV = kPresets[ch].rangeV;
        cd.cardRange = 0;
        cd.probe = 1.0;
        cd.unit = QStringLiteral("V");
        cd.sampleRate = m_sampleRateHz;
        cd.displayVoltPerDiv = kPresets[ch].vdiv;
        cd.displayOffsetV = kPresets[ch].voff;
        cd.offlineData = false;
        m_model->setChannelEnabled(ch, kPresets[ch].enableDefault);
        m_model->setChannelVisible(ch, kPresets[ch].enableDefault);
    }
    for (int ch = 8; ch < m_model->numChannels(); ++ch) {
        m_model->setChannelEnabled(ch, false);
        m_model->setChannelVisible(ch, false);
    }
}

void DemoSignalEngine::ensureProtocolLoops(double sampleRateHz)
{
    const double sr = qBound(200000.0, sampleRateHz, 20000000.0);
    if (qFuzzyCompare(1.0 + m_cachedProtoRate, 1.0 + sr) && !m_modbusLoop.isEmpty())
        return;
    m_cachedProtoRate = sr;

    // 1. CH2: Modbus RTU 115200 8N1 request + response
    m_modbusLoop.clear();
    const double spb = sr / 115200.0;
    const int idlePad = qMax(64, qRound(spb * 28.0));
    m_modbusLoop.fill(3.3, idlePad);
    // Request: Slave 01, FC 03, Reg 0x0010, Count 0x0002 + CRC
    QVector<quint8> req = {0x01, 0x03, 0x00, 0x10, 0x00, 0x02};
    const quint16 reqCrc = SerialDecoder::computeModbusCrc16(req.constData(), req.size());
    req.append(quint8(reqCrc & 0xFFu));
    req.append(quint8((reqCrc >> 8) & 0xFFu));
    for (quint8 b : req) appendUartByte(m_modbusLoop, b, spb);
    for (int i = 0; i < idlePad; ++i) m_modbusLoop.append(3.3);
    // Response: Slave 01, FC 03, Bytes 04, 0x00FA (250), 0x01F4 (500) + CRC
    QVector<quint8> resp = {0x01, 0x03, 0x04, 0x00, 0xFA, 0x01, 0xF4};
    const quint16 respCrc = SerialDecoder::computeModbusCrc16(resp.constData(), resp.size());
    resp.append(quint8(respCrc & 0xFFu));
    resp.append(quint8((respCrc >> 8) & 0xFFu));
    for (quint8 b : resp) appendUartByte(m_modbusLoop, b, spb);
    for (int i = 0; i < idlePad * 2; ++i) m_modbusLoop.append(3.3);

    // 2. CH3/CH4: I2C 100 kHz transaction
    {
        QVector<BusProtocolDecoders::I2cSynthTx> steps;
        BusProtocolDecoders::I2cSynthTx wr;
        wr.address = 0x48;
        wr.isRead = false;
        wr.data = {0x00};
        wr.repeatedStartAfter = true;
        steps.append(wr);

        BusProtocolDecoders::I2cSynthTx rd;
        rd.address = 0x48;
        rd.isRead = true;
        rd.data = {0x19, 0x80};
        rd.nackDataIndex = 1;
        rd.repeatedStartAfter = false;
        steps.append(rd);
        BusProtocolDecoders::synthesizeI2cWaveform(steps, 100000.0, sr, m_i2cSclLoop, m_i2cSdaLoop);
        for (int i = 0; i < idlePad; ++i) {
            m_i2cSclLoop.append(3.3);
            m_i2cSdaLoop.append(3.3);
        }
    }

    // 3. CH5: CAN 250 kbps single-ended dominant-low
    {
        QVector<BusProtocolDecoders::CanSynthFrame> cfs;
        BusProtocolDecoders::CanSynthFrame f1;
        f1.id = 0x123;
        f1.data = {0x48, 0x65, 0x6C, 0x6C};
        cfs.append(f1);
        BusProtocolDecoders::CanSynthFrame f2;
        f2.id = 0x245;
        f2.data = {0x01, 0xF4, 0x0B, 0xB8};
        cfs.append(f2);
        QVector<double> dummyL;
        BusProtocolDecoders::synthesizeCanWaveform(cfs, 250000, sr, false, m_canLoop, dummyL);
        for (int i = 0; i < idlePad; ++i) m_canLoop.append(3.3);
    }

    // 4. CH6: ARINC 429 100 kbps single-ended RZ
    {
        QVector<BusProtocolDecoders::Arinc429WordSpec> words;
        BusProtocolDecoders::Arinc429WordSpec w1;
        w1.labelOctal = 0203; // Altitude
        w1.data = 0x05800u;
        w1.ssm = 3;
        words.append(w1);
        BusProtocolDecoders::Arinc429WordSpec w2;
        w2.labelOctal = 0210; // True Airspeed
        w2.data = 0x02400u;
        w2.ssm = 3;
        words.append(w2);
        QVector<double> dummyB;
        BusProtocolDecoders::synthesizeArinc429Waveform(words, 100000, sr, false, m_a429Loop, dummyB);
    }

    // 5. CH7: MIL-STD-1553B 1 Mbps (effective best at >=5 MSa/s, synthesized at max(sr, 5e6) & decimated if needed)
    {
        const double synthSr = qMax(sr, 5000000.0);
        QVector<BusProtocolDecoders::Mil1553WordSpec> words;
        BusProtocolDecoders::Mil1553WordSpec cmd;
        cmd.kind = BusProtocolDecoders::Mil1553WordKind::Command;
        cmd.payload16 = BusProtocolDecoders::packMil1553Command(3, false, 1, 2);
        cmd.gapAfterUs = 0.0;
        words.append(cmd);

        BusProtocolDecoders::Mil1553WordSpec d0;
        d0.kind = BusProtocolDecoders::Mil1553WordKind::Data;
        d0.payload16 = 0x1234u;
        words.append(d0);

        BusProtocolDecoders::Mil1553WordSpec d1;
        d1.kind = BusProtocolDecoders::Mil1553WordKind::Data;
        d1.payload16 = 0xABCDu;
        d1.gapAfterUs = 6.0; // Compliant 6.0 us RT turnaround
        words.append(d1);

        BusProtocolDecoders::Mil1553WordSpec sts;
        sts.kind = BusProtocolDecoders::Mil1553WordKind::Status;
        sts.payload16 = quint16(3u << 11);
        sts.gapAfterUs = 25.0;
        words.append(sts);

        QVector<double> hiA, dummyB;
        BusProtocolDecoders::synthesizeMil1553Waveform(words, 1000000, synthSr, false, hiA, dummyB);
        if (qFuzzyCompare(synthSr, sr)) {
            m_m1553Loop = std::move(hiA);
        } else {
            const double ratio = synthSr / sr;
            const int outN = qMax(16, int(hiA.size() / ratio));
            m_m1553Loop.resize(outN);
            for (int i = 0; i < outN; ++i)
                m_m1553Loop[i] = hiA.at(qMin(hiA.size() - 1, int(i * ratio)));
        }
    }
}

void DemoSignalEngine::activate(double sampleRateHz)
{
    if (sampleRateHz > 0.0)
        m_sampleRateHz = sampleRateHz;
    m_active = true;
    m_cursorPoints = 0;
    m_frameSeq = 0;
    if (m_model) {
        m_model->clearAllBuffers();
        configureDemoChannelDefaults();
    }
    ensureProtocolLoops(m_sampleRateHz);
    startStream(false);
}

void DemoSignalEngine::deactivate()
{
    stopStream();
    if (!m_active) return;
    m_active = false;
    if (m_model) {
        m_model->setRunning(false);
        m_model->clearAllBuffers();
    }
    emit demoStateChanged(false, false);
}

void DemoSignalEngine::startStream(bool singleShot)
{
    if (!m_active || !m_model) return;
    m_singleShot = singleShot;
    m_model->setRunning(true);
    m_model->setExternalState(singleShot ? QStringLiteral("WAIT") : QStringLiteral("TRIG'D"));
    if (!m_timer.isActive())
        m_timer.start();
    onTick(); // Deliver first frame immediately for 0 ms visual responsiveness
    emit demoStateChanged(m_active, m_timer.isActive());
}

void DemoSignalEngine::stopStream()
{
    if (m_timer.isActive())
        m_timer.stop();
    if (m_model) {
        m_model->setRunning(false);
        m_model->setExternalState(QStringLiteral("STOP"));
    }
    emit demoStateChanged(m_active, false);
}

void DemoSignalEngine::setSampleRateHz(double rateHz)
{
    if (rateHz <= 0.0 || !std::isfinite(rateHz)) return;
    m_sampleRateHz = rateHz;
    if (m_model) {
        for (int ch = 0; ch < qMin(8, m_model->numChannels()); ++ch)
            m_model->channelWritable(ch).sampleRate = m_sampleRateHz;
    }
    ensureProtocolLoops(m_sampleRateHz);
}

void DemoSignalEngine::onTick()
{
    if (!m_active || !m_model) return;
    ensureProtocolLoops(m_sampleRateHz);

    const quint32 mask = m_model->enabledChannelMask() & 0xFFu;
    if (!mask) return;

    // Synthesize ~16384 points per frame, phase-aligned to trigger crossing on CH0 so the
    // live waveform stands rock-steady with natural analog thermal shimmer + occasional glitch!
    constexpr int kChunkPts = 16384;
    const double sr = qMax(10000.0, m_sampleRateHz);
    const double f0 = 10000.0; // 10 kHz carrier (100 us period)
    const double twoPi = 6.283185307179586;

    // Trigger phase alignment when CH0 is trigger source: anchor at the center crosshair of the
    // visible live viewport (which sits 5 * timeScaleMs before the tail of the latest chunk).
    const double halfSpanSec = 5.0 * qMax(0.00001, m_model->timeScaleMs()) * 1e-3;
    const double chunkDurSec = double(kChunkPts) / sr;
    const double centerSec = qBound(0.0, chunkDurSec - halfSpanSec, chunkDurSec);
    double phaseShiftSec = 0.0;
    if (m_model->trigMode() == TrigMode::Channel && m_model->trigSource() == 0) {
        const double normLv = qBound(-0.98, m_model->trigLevel() / 3.1, 0.98);
        double ang = std::asin(normLv);
        if (m_model->trigEdge() == TrigEdge::Falling)
            ang = 3.141592653589793 - ang;
        phaseShiftSec = (ang / (twoPi * f0)) - centerSec;
    } else {
        // Gentle slow phase drift when in free-run Software trigger mode
        phaseShiftSec = double(m_frameSeq) * 0.0000015;
    }

    const bool injectPhosphorGlitch = ((m_frameSeq % 8ULL) == 5ULL); // Periodic rare glitch for DPO phosphor halo!
    const double glitchCenterSec = centerSec + qMin(0.0000125, 0.25 * halfSpanSec);
    const double phaseJitter = nextGaussian() * (0.18e-6);           // Subtle realistic trigger jitter (180 ns)

    for (int ch = 0; ch < 8; ++ch) {
        if (!(mask & (1u << ch))) continue;
        auto &cd = m_model->channelWritable(ch);
        cd.sampleRate = sr;
        cd.offlineData = false;
        const double k = VoltageConverter::makeK(cd.rangeVpp, cd.probe, cd.cardRange);
        const double invK = (k > 1e-12) ? (1.0 / k) : 1000.0;

        QVector<qint16> buf(kChunkPts);
        for (int i = 0; i < kChunkPts; ++i) {
            const double rawSec = double(i) / sr;
            const double t = rawSec + phaseShiftSec + phaseJitter;
            double v = 0.0;
            switch (ch) {
            case 0: {
                // Fundamental 10 kHz + subtle 3rd/5th harmonic + 38 mV thermal noise
                const double ph = twoPi * f0 * t;
                v = 2.85 * std::sin(ph) + 0.22 * std::sin(3.0 * ph + 0.35) + 0.06 * std::cos(5.0 * ph);
                v += nextGaussian() * 0.038;
                // Rare metastable runt/glitch spike near visible center to showcase DPO intensity grading!
                if (injectPhosphorGlitch) {
                    const double dtUs = (rawSec - glitchCenterSec) * 1e6;
                    if (std::fabs(dtUs) < 2.2)
                        v += 1.75 * std::exp(-(dtUs * dtUs) / 0.55);
                }
                break;
            }
            case 1: {
                // 3.3V DC-DC rail + 50 kHz sawtooth ripple + high-freq switching ringing
                const double fSw = 50000.0;
                const double cyc = std::fmod(std::fabs(t) * fSw, 1.0);
                const double ripple = 0.24 * (cyc - 0.5);
                const double ring = 0.42 * std::exp(-cyc * 14.0) * std::sin(twoPi * 850000.0 * t);
                const double ring2 = (cyc > 0.48 && cyc < 0.75)
                    ? (-0.28 * std::exp(-(cyc - 0.48) * 18.0) * std::sin(twoPi * 920000.0 * t)) : 0.0;
                v = 1.65 + ripple + ring + ring2 + nextGaussian() * 0.022;
                break;
            }
            case 2:
                v = m_modbusLoop.isEmpty() ? 3.3
                    : (m_modbusLoop.at(i % m_modbusLoop.size()) + nextGaussian() * 0.018);
                break;
            case 3:
                v = m_i2cSclLoop.isEmpty() ? 3.3
                    : (m_i2cSclLoop.at(i % m_i2cSclLoop.size()) + nextGaussian() * 0.015);
                break;
            case 4:
                v = m_i2cSdaLoop.isEmpty() ? 3.3
                    : (m_i2cSdaLoop.at(i % m_i2cSdaLoop.size()) + nextGaussian() * 0.015);
                break;
            case 5:
                v = m_canLoop.isEmpty() ? 3.3
                    : (m_canLoop.at(i % m_canLoop.size()) + nextGaussian() * 0.020);
                break;
            case 6:
                v = m_a429Loop.isEmpty() ? 0.0
                    : (m_a429Loop.at(i % m_a429Loop.size()) + nextGaussian() * 0.030);
                break;
            case 7:
            default:
                v = m_m1553Loop.isEmpty() ? 0.0
                    : (m_m1553Loop.at(i % m_m1553Loop.size()) + nextGaussian() * 0.030);
                break;
            }
            const double code = qBound(-32767.0, std::round((v - cd.offsetV) * invK), 32767.0);
            buf[i] = static_cast<qint16>(code);
        }

        if (!cd.ring)
            cd.ring = std::make_unique<SpscRingI16>(1u << 20);
        cd.ring->write(buf.constData(), quint32(kChunkPts));
    }

    const quint64 firstPt = m_cursorPoints;
    m_cursorPoints += quint64(kChunkPts);
    ++m_frameSeq;

    m_model->setExternalState(QStringLiteral("TRIG'D"));
    m_model->notifyDataArrived(mask, firstPt, m_cursorPoints);
    emit demoFrameDelivered(mask, firstPt, m_cursorPoints, quint16(kChunkPts));

    if (m_singleShot) {
        stopStream();
    }
}
