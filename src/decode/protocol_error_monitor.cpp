#include "protocol_error_monitor.h"
#include "scope_dsp.h"
#include "scope_simd.h"
#include "scope_thread_pools.h"
#include "smb_record_reader.h"
#include "voltageconverter.h"
#include "waveformmodel.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QtConcurrentRun>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

QMutex g_masterLogMutex;

uint8_t rangeCodeForNominal(double nominalV, uint8_t cardRange)
{
    static const double kRanges[13] = {
        0.0,
        0.3125, 0.625, 1.25, 2.5, 5.0, 10.0, 20.0, 40.0,
        0.1, 0.2, 0.5, 1.0
    };
    const int lo = (cardRange == 1) ? 3 : 1;
    const int hi = (cardRange == 0) ? 6 : (cardRange == 1 ? 8 : 12);
    int best = (cardRange == 1) ? 5 : 5;
    double bestErr = 1e30;
    for (int i = lo; i <= hi; ++i) {
        const double err = std::fabs(nominalV - kRanges[i]);
        if (err < bestErr) {
            bestErr = err;
            best = i;
        }
    }
    return uint8_t(best);
}

QString couplingToText(CouplingMode c)
{
    switch (c) {
    case CouplingMode::AC:  return QStringLiteral("AC");
    case CouplingMode::GND: return QStringLiteral("GND");
    default:                return QStringLiteral("DC");
    }
}

QByteArray csvEscape(const QString &s)
{
    QByteArray b = s.toUtf8();
    if (b.indexOf('"') >= 0)
        b.replace("\"", "\"\"");
    return b;
}

quint32 nextPow2(quint64 v)
{
    quint64 p = 1ULL << 20; // 至少 1M 点/通道
    while (p < v && p < (1ULL << 22))
        p <<= 1;
    return quint32(p);
}

qint16 clampVoltToI16(double v, double scale, double offset)
{
    if (std::fabs(scale) < 1e-18) return 0;
    const double q = std::round((v - offset) / scale);
    if (q > 32767.0) return 32767;
    if (q < -32768.0) return -32768;
    return qint16(q);
}

int advancePatternMatch(int curPos, quint32 val, const QVector<quint32> &pat)
{
    if (pat.isEmpty()) return 0;
    if (val == pat.at(curPos))
        return curPos + 1;
    // 简短回退（支持如 "AA AA BB" 重叠前缀）
    while (curPos > 0) {
        --curPos;
        if (val == pat.at(curPos))
            return curPos + 1;
    }
    return (val == pat.at(0)) ? 1 : 0;
}

QString formatHexValue(quint32 val, int bits)
{
    const int digits = qBound(2, (bits + 3) / 4, 8);
    return QStringLiteral("0x%1").arg(val, digits, 16, QLatin1Char('0')).toUpper();
}

QString busKindCode(ProtocolBusKind bus)
{
    switch (bus) {
    case ProtocolBusKind::Spi:      return QStringLiteral("SPI");
    case ProtocolBusKind::I2c:      return QStringLiteral("I2C");
    case ProtocolBusKind::Can:      return QStringLiteral("CAN");
    case ProtocolBusKind::Arinc429: return QStringLiteral("ARINC429");
    case ProtocolBusKind::Mil1553:  return QStringLiteral("MIL1553B");
    case ProtocolBusKind::Serial:
    default:                        return QStringLiteral("SERIAL");
    }
}

int genericBusOverlapSamples(const GenericBusFullConfig &cfg, double rate)
{
    if (!(rate > 0.0)) rate = 1000000.0;
    switch (cfg.bus) {
    case ProtocolBusKind::I2c:
        return qBound(2048, int(std::ceil(rate * 0.005)), 131072);
    case ProtocolBusKind::Can:
        return qBound(2048, int(std::ceil(rate * 220.0 / double(qMax(5000, cfg.can.bitrate)))), 131072);
    case ProtocolBusKind::Arinc429:
        return qBound(1024, int(std::ceil(rate * 72.0 / double(qMax(1000, cfg.a429.bitrate)))), 131072);
    case ProtocolBusKind::Mil1553:
        return qBound(2048, int(std::ceil(rate * 900.0 / double(qMax(100000, cfg.m1553.bitrate)))), 131072);
    default:
        return 4096;
    }
}

// 合成一段带真实可验证错误的串口物理电压序列（用于无下位机自测）
void synthSerialTestWave(const SerialDecoderConfig &cfg,
                         double sampleRate,
                         double totalMs,
                         double errorAtMs,
                         bool forceParityErr,
                         bool forceBreak,
                         QVector<double> &outLogicV)
{
    const int totalPts = qMax(1024, int(std::llround(totalMs * 1e-3 * sampleRate)));
    const double spb = sampleRate / double(qMax(300, cfg.baudRate));
    const double hiV = cfg.differential ? 2.5 : (cfg.protocol == SerialProtocol::Rs232 ? 6.0 : 3.3);
    const double loV = cfg.differential ? -2.5 : (cfg.protocol == SerialProtocol::Rs232 ? -6.0 : 0.0);
    auto logicToVolt = [&](int bit) -> double {
        const int eff = cfg.invertLogic ? (bit ? 0 : 1) : bit;
        return eff ? hiV : loV;
    };

    outLogicV.fill(logicToVolt(1), totalPts);

    auto writeBitSpan = [&](double &cursor, double bitsLen, int bitVal) {
        const int i0 = qMax(0, int(std::floor(cursor)));
        const int i1 = qMin(totalPts, int(std::floor(cursor + bitsLen * spb)));
        const double v = logicToVolt(bitVal);
        for (int i = i0; i < i1; ++i)
            outLogicV[i] = v;
        cursor += bitsLen * spb;
    };

    auto writeByte = [&](double &cursor, quint16 value, bool badParity, bool badStop, bool isBreak) {
        const int dataBits = qBound(5, cfg.dataBits, 9);
        if (isBreak) {
            writeBitSpan(cursor, double(dataBits) + 4.5, 0);
            writeBitSpan(cursor, 2.5, 1);
            return;
        }
        // Start bit = 0
        writeBitSpan(cursor, 1.0, 0);
        int ones = 0;
        for (int b = 0; b < dataBits; ++b) {
            const int bitIdx = (cfg.bitOrder == SerialBitOrder::MsbFirst) ? (dataBits - 1 - b) : b;
            const int bit = int((value >> bitIdx) & 1u);
            ones += bit;
            writeBitSpan(cursor, 1.0, bit);
        }
        if (cfg.parity != SerialParity::None) {
            int pBit = 0;
            switch (cfg.parity) {
            case SerialParity::Even:  pBit = (ones & 1); break;
            case SerialParity::Odd:   pBit = ((ones & 1) == 0) ? 1 : 0; break;
            case SerialParity::Mark:  pBit = 1; break;
            case SerialParity::Space: pBit = 0; break;
            default: break;
            }
            if (badParity) pBit ^= 1;
            writeBitSpan(cursor, 1.0, pBit);
        }
        const double stopBits = qMax(1.0, cfg.stopBits);
        if (badStop) {
            writeBitSpan(cursor, stopBits, 0); // 破坏停止位 -> Framing Error
            writeBitSpan(cursor, 2.0, 1);      // 回到空闲高电平
        } else {
            writeBitSpan(cursor, stopBits, 1);
        }
    };

    const double errSample = errorAtMs * 1e-3 * sampleRate;
    const double frameBits = 1.0 + double(qBound(5, cfg.dataBits, 9)) +
                             (cfg.parity != SerialParity::None ? 1.0 : 0.0) + qMax(1.0, cfg.stopBits);
    const double frameSamples = frameBits * spb;

    // 1. 异常前：写入 2 帧干净报文 ("OK")
    double cur = qMax(spb * 4.0, errSample - frameSamples * 6.0);
    if (cur + frameSamples * 3.0 < errSample) {
        writeByte(cur, 'O', false, false, false);
        writeByte(cur, 'K', false, false, false);
    }

    // 2. 异常点：按勾选条件注入真实协议错误
    cur = errSample;
    const bool doParity = forceParityErr && (cfg.parity != SerialParity::None);
    const bool doBreak = !doParity && forceBreak;
    const bool doFraming = !doParity && !doBreak;
    writeByte(cur, 0xE7u, doParity, doFraming, doBreak);

    // 3. 异常后：空隙 5 bit 后写入 2 帧恢复报文 ("GO")
    cur += spb * 5.0;
    if (cur + frameSamples * 2.5 < double(totalPts)) {
        writeByte(cur, 'G', false, false, false);
        writeByte(cur, 'O', false, false, false);
    }
}

} // namespace

QString ProtocolErrorMonitorConfig::defaultSaveRootDir()
{
    const QString appDir = QCoreApplication::applicationDirPath();
    if (!appDir.isEmpty() && QFileInfo(appDir).isWritable())
        return QDir::cleanPath(QDir(appDir).filePath(QStringLiteral("ErrorCaptures")));
    const QString docs = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    return QDir::cleanPath(QDir(docs.isEmpty() ? QDir::tempPath() : docs)
        .filePath(QStringLiteral("ScopeErrorCaptures")));
}

ProtocolErrorMonitor::ProtocolErrorMonitor(QObject *parent)
    : QObject(parent),
      m_inFlightSaves(std::make_shared<std::atomic<int>>(0))
{
    m_watchdogTimer.setInterval(40);
    connect(&m_watchdogTimer, &QTimer::timeout, this, &ProtocolErrorMonitor::onWatchdogTick);
}

ProtocolErrorMonitor::~ProtocolErrorMonitor()
{
    stop();
    waitForPendingSaves(5000);
}

int ProtocolErrorMonitor::primaryMonitorChannel() const
{
    if (isGenericBusKind(m_busKind))
        return m_busCfg.primaryChannel();
    return (m_busKind == ProtocolBusKind::Spi) ? m_spiCfg.sclkCh : m_serCfg.chA;
}

bool ProtocolErrorMonitor::start(WaveformModel *model,
                                 ProtocolBusKind busKind,
                                 const SerialDecoderConfig &serCfg,
                                 const SpiDecoderConfig &spiCfg,
                                 const ProtocolErrorMonitorConfig &monCfg,
                                 QString *errOut,
                                 const GenericBusFullConfig &busCfg)
{
    stop();
    if (!model) {
        if (errOut) *errOut = QStringLiteral("波形数据模型未就绪");
        return false;
    }
    if (!model->ringsAllowed()) {
        if (errOut) *errOut = QStringLiteral("当前波形模型未启用实时环形缓冲");
        return false;
    }

    GenericBusFullConfig effBusCfg = busCfg;
    effBusCfg.bus = busKind;

    if (isGenericBusKind(busKind)) {
        if (!effBusCfg.isValid(model->numChannels())) {
            if (errOut) {
                *errOut = QStringLiteral("%1 通道映射或阈值配置无效")
                    .arg(BusProtocolDecoders::busDisplayName(busKind));
            }
            return false;
        }
    } else if (busKind == ProtocolBusKind::Spi) {
        if (!spiCfg.isChannelConfigValid(model->numChannels())) {
            if (errOut) *errOut = QStringLiteral("SPI 通道映射无效（至少需要 SCLK 与 MOSI/MISO 之一）");
            return false;
        }
    } else {
        if (serCfg.chA < 0 || serCfg.chA >= model->numChannels()) {
            if (errOut) *errOut = QStringLiteral("串口主通道编号无效");
            return false;
        }
        if (serCfg.differential && (serCfg.chB < 0 || serCfg.chB >= model->numChannels())) {
            if (errOut) *errOut = QStringLiteral("差分副通道编号无效");
            return false;
        }
    }

    m_monCfg = monCfg;
    if (m_monCfg.saveRootDir.trimmed().isEmpty())
        m_monCfg.saveRootDir = ProtocolErrorMonitorConfig::defaultSaveRootDir();
    m_monCfg.preTriggerMs = qBound(0.1, m_monCfg.preTriggerMs, 2000.0);
    m_monCfg.postTriggerMs = qBound(0.1, m_monCfg.postTriggerMs, 2000.0);
    m_monCfg.cooldownMs = qBound(50.0, m_monCfg.cooldownMs, 600000.0);
    m_monCfg.maxSavedEvents = qBound(1, m_monCfg.maxSavedEvents, 10000);
    m_monCfg.maxDiskQuotaMB = qBound(32, m_monCfg.maxDiskQuotaMB, 1048576);

    if (!QDir().mkpath(m_monCfg.saveRootDir)) {
        if (errOut) *errOut = QStringLiteral("无法创建保存目录：%1").arg(m_monCfg.saveRootDir);
        return false;
    }

    m_model = model;
    m_busKind = busKind;
    m_serCfg = serCfg;
    m_spiCfg = spiCfg;
    m_busCfg = effBusCfg;
    parseMatchPattern();

    // 确保所需通道的环形缓冲足够容纳 pre+post 窗口（2× 安全裕量，最大 4M 点/通道）
    const int primaryCh = primaryMonitorChannel();
    double estRate = (primaryCh >= 0 && primaryCh < model->numChannels())
        ? model->channel(primaryCh).sampleRate : 1000000.0;
    if (!(estRate > 0.0)) estRate = 1000000.0;
    const quint64 neededPts = quint64(std::ceil((m_monCfg.preTriggerMs + m_monCfg.postTriggerMs) * 1e-3 * estRate)) * 2ULL + 16384ULL;
    const quint32 ringCap = nextPow2(neededPts);
    const QVector<int> saveChs = collectSaveChannels();
    for (int ch : saveChs) {
        if (ch >= 0 && ch < model->numChannels())
            model->ensureChannelRing(ch, ringCap);
    }

    m_streamSampleRate = 0.0;
    m_hasCursor = false;
    m_indexedMode = false;
    m_lastScannedGlobal = 0;
    m_lastCompletedVersion = model->dataVersion();
    m_hasLastTrigger = false;
    m_lastTriggerSample = 0;
    m_lastTriggerElapsedMs = -1;
    m_pending = PendingCapture{};
    m_scannedSamples = 0;
    m_decodedItems = 0;
    m_detectedErrors = 0;
    m_quotaReached = false;
    m_lastStatsEmitMs = -1000;

    // 如果启动时环里已有历史点，从最新点起开始监控（不把旧历史误报为新事件）
    if (primaryCh >= 0 && primaryCh < model->numChannels()) {
        const SpscRingI16 *ring = model->channel(primaryCh).ring.get();
        if (ring && ring->available() > 0) {
            m_indexedMode = ring->indexed();
            m_lastScannedGlobal = m_indexedMode ? ring->endPoint() : ring->totalWritten();
            m_hasCursor = true;
        }
    }

    resetStreamDecoders(estRate);

    m_connData = connect(model, &WaveformModel::dataChanged,
                         this, &ProtocolErrorMonitor::onModelDataChanged);
    m_connCleared = connect(model, &WaveformModel::buffersCleared,
                            this, &ProtocolErrorMonitor::onModelBuffersCleared);

    m_running = true;
    m_sessionTimer.start();
    m_watchdogTimer.start();

    emit runningChanged(true);
    emitStatsNow();
    return true;
}

void ProtocolErrorMonitor::stop()
{
    if (!m_running && !m_connData && !m_connCleared)
        return;

    m_watchdogTimer.stop();
    if (m_connData) {
        disconnect(m_connData);
        m_connData = QMetaObject::Connection();
    }
    if (m_connCleared) {
        disconnect(m_connCleared);
        m_connCleared = QMetaObject::Connection();
    }

    // 若停止瞬间仍有待收尾的后触发抓捕，尽力立即截断并落盘
    if (m_pending.active && m_model) {
        const int primaryCh = primaryMonitorChannel();
        if (primaryCh >= 0 && primaryCh < m_model->numChannels()) {
            const SpscRingI16 *ring = m_model->channel(primaryCh).ring.get();
            if (ring && ring->available() > 0) {
                const quint64 curEnd = m_pending.indexedSource ? ring->endPoint() : ring->totalWritten();
                tryFinalizePendingRingCapture(curEnd, true);
            }
        }
        m_pending.active = false;
    }

    const bool wasRunning = m_running;
    m_running = false;
    if (wasRunning) {
        emit runningChanged(false);
        emitStatsNow();
    }
}

void ProtocolErrorMonitor::updateProtocolConfig(ProtocolBusKind busKind,
                                                const SerialDecoderConfig &serCfg,
                                                const SpiDecoderConfig &spiCfg,
                                                const GenericBusFullConfig &busCfg)
{
    m_busKind = busKind;
    m_serCfg = serCfg;
    m_spiCfg = spiCfg;
    m_busCfg = busCfg;
    m_busCfg.bus = busKind;
    if (!m_running || !m_model) return;

    m_pending.active = false;
    m_hasCursor = false;
    const int primaryCh = primaryMonitorChannel();
    if (primaryCh >= 0 && primaryCh < m_model->numChannels()) {
        const SpscRingI16 *ring = m_model->channel(primaryCh).ring.get();
        if (ring && ring->available() > 0) {
            m_indexedMode = ring->indexed();
            m_lastScannedGlobal = m_indexedMode ? ring->endPoint() : ring->totalWritten();
            m_hasCursor = true;
        }
    }
    const double rate = (primaryCh >= 0 && primaryCh < m_model->numChannels() && m_model->channel(primaryCh).sampleRate > 0.0)
        ? m_model->channel(primaryCh).sampleRate : 1000000.0;
    resetStreamDecoders(rate);
    emitStatsNow();
}

void ProtocolErrorMonitor::clearEvents()
{
    m_events.clear();
    m_nextEventIndex = 1;
    m_totalSavedBytes = 0;
    m_detectedErrors = 0;
    m_quotaReached = false;
    emitStatsNow();
}

ProtocolErrorMonitorStats ProtocolErrorMonitor::currentStats() const
{
    ProtocolErrorMonitorStats st;
    st.running = m_running;
    st.elapsedMs = m_running ? m_sessionTimer.elapsed() : 0;
    st.scannedSamples = m_scannedSamples;
    st.decodedItems = m_decodedItems;
    st.detectedErrors = m_detectedErrors;
    st.savedEvents = m_events.size();
    st.inFlightSaves = m_inFlightSaves ? m_inFlightSaves->load(std::memory_order_acquire) : 0;
    st.totalSavedBytes = m_totalSavedBytes;
    st.quotaReached = m_quotaReached;

    if (!m_running) {
        if (m_events.isEmpty())
            st.statusText = QStringLiteral("未启动（正常波形零落盘，命中异常自动截取前后片段）");
        else
            st.statusText = QStringLiteral("已停止 · 本次已捕获 %1 段异常（共 %2 MB）")
                .arg(m_events.size())
                .arg(double(m_totalSavedBytes) / (1024.0 * 1024.0), 0, 'f', 2);
    } else if (m_quotaReached) {
        st.statusText = QStringLiteral("已达捕获上限/配额（已存 %1 段 / %2 MB），暂停继续落盘")
            .arg(m_events.size())
            .arg(double(m_totalSavedBytes) / (1024.0 * 1024.0), 0, 'f', 2);
    } else {
        const qint64 secs = st.elapsedMs / 1000;
        const int hh = int(secs / 3600);
        const int mm = int((secs % 3600) / 60);
        const int ss = int(secs % 60);
        const QString dur = QStringLiteral("%1:%2:%3")
            .arg(hh, 2, 10, QLatin1Char('0'))
            .arg(mm, 2, 10, QLatin1Char('0'))
            .arg(ss, 2, 10, QLatin1Char('0'));
        QString scanStr;
        if (m_scannedSamples >= 1000000000ULL)
            scanStr = QStringLiteral("%1 G点").arg(double(m_scannedSamples) / 1e9, 0, 'f', 2);
        else if (m_scannedSamples >= 1000000ULL)
            scanStr = QStringLiteral("%1 M点").arg(double(m_scannedSamples) / 1e6, 0, 'f', 2);
        else if (m_scannedSamples >= 1000ULL)
            scanStr = QStringLiteral("%1 K点").arg(double(m_scannedSamples) / 1e3, 0, 'f', 1);
        else
            scanStr = QStringLiteral("%1 点").arg(m_scannedSamples);
        st.statusText = QStringLiteral("监控中 %1 · 已扫 %2 · 捕获 %3 段%4")
            .arg(dur, scanStr)
            .arg(m_events.size())
            .arg(st.inFlightSaves > 0 ? QStringLiteral(" (写盘中 %1)").arg(st.inFlightSaves) : QString());
    }
    return st;
}

void ProtocolErrorMonitor::parseMatchPattern()
{
    m_matchPattern.clear();
    m_serMatchPos = {{0, 0}};
    m_spiMosiMatchPos = 0;
    m_spiMisoMatchPos = 0;

    QString raw = m_monCfg.matchHexPattern.trimmed();
    if (raw.isEmpty()) return;
    raw.replace(QLatin1Char(','), QLatin1Char(' '));
    raw.replace(QLatin1Char(';'), QLatin1Char(' '));
    const QStringList parts = raw.split(QLatin1Char(' '), QString::SkipEmptyParts);
    for (QString tok : parts) {
        if (tok.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
            tok = tok.mid(2);
        bool ok = false;
        const quint32 val = tok.toUInt(&ok, 16);
        if (ok) m_matchPattern.append(val);
    }
}

void ProtocolErrorMonitor::resetStreamDecoders(double sampleRate)
{
    if (!(sampleRate > 0.0)) sampleRate = 1000000.0;
    m_streamSampleRate = sampleRate;
    m_serMatchPos = {{0, 0}};
    m_spiMosiMatchPos = 0;
    m_spiMisoMatchPos = 0;
    m_busWinA.clear();
    m_busWinB.clear();
    m_busWinStartGlobal = 0;
    m_busCommittedStart = 0;

    if (isGenericBusKind(m_busKind)) {
        return;
    }
    if (m_busKind == ProtocolBusKind::Spi) {
        m_spiDec.begin(m_spiCfg, sampleRate, 0.0);
        m_spiDec.setCompactSinks(
            [this](const CompactSpiWord *words, size_t count) {
                handleSpiWords(words, count);
            },
            nullptr, 0, 0);
    } else {
        m_serTxDec.begin(0, m_serCfg, sampleRate, 0.0);
        m_serTxDec.setCompactSink([this](const CompactSerialFrame *frames, size_t count) {
            handleSerialFrames(0, frames, count);
        });
        if (m_serCfg.hasRxBus()) {
            m_serRxDec.begin(1, m_serCfg, sampleRate, 0.0);
            m_serRxDec.setCompactSink([this](const CompactSerialFrame *frames, size_t count) {
                handleSerialFrames(1, frames, count);
            });
        }
    }
}

void ProtocolErrorMonitor::handleSerialFrames(int busId, const CompactSerialFrame *frames, size_t count)
{
    m_decodedItems += quint64(count);
    const int bIdx = (busId == 1) ? 1 : 0;
    const QString busTag = (m_serCfg.protocol == SerialProtocol::Rs422)
        ? (busId == 1 ? QStringLiteral("RX") : QStringLiteral("TX"))
        : (m_serCfg.protocol == SerialProtocol::Rs485 ? QStringLiteral("485") : QStringLiteral("BUS"));

    for (size_t i = 0; i < count; ++i) {
        const auto &cf = frames[i];
        QString errType;
        if (m_monCfg.catchBreak && cf.isBreak()) {
            errType = QStringLiteral("总线中断(BREAK)");
        } else if (m_monCfg.catchParityErr && cf.parityError()) {
            errType = QStringLiteral("校验错误");
        } else if (m_monCfg.catchFramingErr && cf.framingError()) {
            errType = QStringLiteral("帧格式错");
        } else if (!m_matchPattern.isEmpty()) {
            m_serMatchPos[size_t(bIdx)] = advancePatternMatch(m_serMatchPos[size_t(bIdx)], cf.value, m_matchPattern);
            if (m_serMatchPos[size_t(bIdx)] >= m_matchPattern.size()) {
                errType = QStringLiteral("特征匹配");
                m_serMatchPos[size_t(bIdx)] = 0;
            }
        }
        if (errType.isEmpty()) continue;

        ++m_detectedErrors;
        const QString valStr = formatHexValue(cf.value, m_serCfg.dataBits);
        const QString summary = QStringLiteral("%1 %2 · %3").arg(busTag, valStr, errType);
        evaluateTrigger(cf.startSample, errType, summary, false);
    }
}

void ProtocolErrorMonitor::handleSpiWords(const CompactSpiWord *words, size_t count)
{
    m_decodedItems += quint64(count);
    for (size_t i = 0; i < count; ++i) {
        const auto &cw = words[i];
        QString errType;
        if (m_monCfg.catchIncompleteWord && cw.incompleteWord()) {
            errType = QStringLiteral("SPI残缺字");
        } else if (m_monCfg.catchClkGlitch && cw.clkGlitchWarning()) {
            errType = QStringLiteral("SPI时钟毛刺");
        } else if (!m_matchPattern.isEmpty()) {
            bool hit = false;
            if (cw.hasMosi()) {
                m_spiMosiMatchPos = advancePatternMatch(m_spiMosiMatchPos, cw.mosiValue, m_matchPattern);
                if (m_spiMosiMatchPos >= m_matchPattern.size()) {
                    hit = true;
                    m_spiMosiMatchPos = 0;
                }
            }
            if (!hit && cw.hasMiso()) {
                m_spiMisoMatchPos = advancePatternMatch(m_spiMisoMatchPos, cw.misoValue, m_matchPattern);
                if (m_spiMisoMatchPos >= m_matchPattern.size()) {
                    hit = true;
                    m_spiMisoMatchPos = 0;
                }
            }
            if (hit) errType = QStringLiteral("特征匹配");
        }
        if (errType.isEmpty()) continue;

        ++m_detectedErrors;
        const int bits = (cw.bitCount > 0) ? int(cw.bitCount) : m_spiCfg.wordBits;
        QStringList valParts;
        if (cw.hasMosi()) valParts << QStringLiteral("MOSI=%1").arg(formatHexValue(cw.mosiValue, bits));
        if (cw.hasMiso()) valParts << QStringLiteral("MISO=%1").arg(formatHexValue(cw.misoValue, bits));
        const QString summary = QStringLiteral("Tx#%1 %2 (%3/%4b) · %5")
            .arg(cw.transactionId + 1u)
            .arg(valParts.join(QLatin1Char(' ')))
            .arg(bits)
            .arg(m_spiCfg.wordBits)
            .arg(errType);
        evaluateTrigger(cw.startSample, errType, summary, false);
    }
}

bool ProtocolErrorMonitor::matchGenericBusFramePattern(const BusDecodedFrame &f) const
{
    if (m_matchPattern.isEmpty()) return false;
    const int patLen = m_matchPattern.size();
    if (patLen == 1) {
        const quint32 target = m_matchPattern.at(0);
        if (f.primaryId == target) return true;
        for (quint32 v : f.payloadValues) {
            if (v == target) return true;
        }
        return false;
    }
    QVector<quint32> seq;
    seq.reserve(1 + f.payloadValues.size());
    seq.append(f.primaryId);
    for (quint32 v : f.payloadValues) seq.append(v);
    if (seq.size() < patLen) return false;
    for (int i = 0; i <= seq.size() - patLen; ++i) {
        bool allMatch = true;
        for (int k = 0; k < patLen; ++k) {
            if (seq.at(i + k) != m_matchPattern.at(k)) {
                allMatch = false;
                break;
            }
        }
        if (allMatch) return true;
    }
    return false;
}

void ProtocolErrorMonitor::decodeGenericBusWindow(bool flushTail)
{
    if (m_busWinA.size() < 16) return;

    BusDecodeResult res;
    switch (m_busKind) {
    case ProtocolBusKind::I2c:
        res = BusProtocolDecoders::decodeI2c(m_busCfg.i2c, m_streamSampleRate, 0.0, m_busWinA, m_busWinB);
        break;
    case ProtocolBusKind::Can:
        res = BusProtocolDecoders::decodeCan(
            m_busCfg.can, m_streamSampleRate, 0.0, m_busWinA,
            m_busCfg.can.differential ? m_busWinB : QVector<double>());
        break;
    case ProtocolBusKind::Arinc429:
        res = BusProtocolDecoders::decodeArinc429(
            m_busCfg.a429, m_streamSampleRate, 0.0, m_busWinA,
            m_busCfg.a429.differential ? m_busWinB : QVector<double>());
        break;
    case ProtocolBusKind::Mil1553:
        res = BusProtocolDecoders::decodeMil1553(
            m_busCfg.m1553, m_streamSampleRate, 0.0, m_busWinA,
            m_busCfg.m1553.differential ? m_busWinB : QVector<double>());
        break;
    default:
        return;
    }

    const int overlap = genericBusOverlapSamples(m_busCfg, m_streamSampleRate);
    const quint64 winLen = quint64(m_busWinA.size());
    const quint64 safeEndLocal = flushTail
        ? winLen
        : (winLen > quint64(overlap / 2) ? (winLen - quint64(overlap / 2)) : 0ULL);

    for (const auto &f : res.frames) {
        const quint64 gStart = m_busWinStartGlobal + f.startSample;
        if (gStart < m_busCommittedStart)
            continue;
        if (!flushTail && f.endSample > safeEndLocal)
            break;
        m_busCommittedStart = gStart + 1ULL;
        ++m_decodedItems;

        QString errType;
        if (m_monCfg.catchGenericBusErr && f.hasError) {
            errType = f.statusText.isEmpty() ? QStringLiteral("协议错误") : f.statusText;
        } else if (!m_matchPattern.isEmpty() && matchGenericBusFramePattern(f)) {
            errType = QStringLiteral("特征匹配");
        }
        if (errType.isEmpty()) continue;

        ++m_detectedErrors;
        const QString summary = QStringLiteral("%1 %2 %3 · %4")
            .arg(f.typeTag, f.idText, f.dataText, errType).simplified();
        evaluateTrigger(gStart, errType, summary, false);
    }

    if (m_busWinA.size() > overlap * 2) {
        const int drop = m_busWinA.size() - overlap;
        m_busWinA.remove(0, drop);
        if (!m_busWinB.isEmpty())
            m_busWinB.remove(0, qMin(drop, m_busWinB.size()));
        m_busWinStartGlobal += quint64(drop);
        if (m_busCommittedStart < m_busWinStartGlobal)
            m_busCommittedStart = m_busWinStartGlobal;
    }
}

void ProtocolErrorMonitor::evaluateTrigger(quint64 errorGlobalSample,
                                           const QString &errorType,
                                           const QString &summary,
                                           bool fromFiniteCapture)
{
    if (!m_running || !m_model) return;

    // 1. 配额与上限保护
    const int plannedCount = m_events.size() + (m_inFlightSaves ? m_inFlightSaves->load(std::memory_order_acquire) : 0);
    const quint64 maxBytes = quint64(m_monCfg.maxDiskQuotaMB) * 1024ULL * 1024ULL;
    if (plannedCount >= m_monCfg.maxSavedEvents || m_totalSavedBytes >= maxBytes) {
        if (!m_quotaReached) {
            m_quotaReached = true;
            emitStatsNow();
        }
        return;
    }

    // 2. 冷却去重保护（流模式按信号样点时间精确计算，有限帧按真实经过时间）
    if (m_hasLastTrigger) {
        if (fromFiniteCapture) {
            if (m_lastTriggerElapsedMs >= 0 &&
                double(m_sessionTimer.elapsed() - m_lastTriggerElapsedMs) < m_monCfg.cooldownMs)
                return;
        } else if (errorGlobalSample >= m_lastTriggerSample && m_streamSampleRate > 0.0) {
            const double dtMs = double(errorGlobalSample - m_lastTriggerSample) * 1000.0 / m_streamSampleRate;
            if (dtMs < m_monCfg.cooldownMs)
                return;
        }
    }

    if (fromFiniteCapture) {
        m_hasLastTrigger = true;
        m_lastTriggerSample = errorGlobalSample;
        m_lastTriggerElapsedMs = m_sessionTimer.elapsed();
        dispatchFiniteCaptureSave(errorGlobalSample, errorType, summary);
        return;
    }

    // 3. 环形流模式：挂起一个 [preStart, targetEnd] 抓取请求，等待后触发样本到齐后一次性无损截片
    if (m_pending.active)
        return;

    const quint64 prePts = quint64(std::llround(m_monCfg.preTriggerMs * 1e-3 * m_streamSampleRate));
    const quint64 postPts = quint64(std::llround(m_monCfg.postTriggerMs * 1e-3 * m_streamSampleRate));
    m_pending.active = true;
    m_pending.indexedSource = m_indexedMode;
    m_pending.errorGlobalSample = errorGlobalSample;
    m_pending.preStartSample = (errorGlobalSample > prePts) ? (errorGlobalSample - prePts) : 0ULL;
    m_pending.targetEndSample = errorGlobalSample + qMax<quint64>(16ULL, postPts);
    m_pending.createdElapsedMs = m_sessionTimer.elapsed();
    m_pending.wallTime = QDateTime::currentDateTime();
    m_pending.errorType = errorType;
    m_pending.summary = summary;

    m_hasLastTrigger = true;
    m_lastTriggerSample = errorGlobalSample;
    m_lastTriggerElapsedMs = m_sessionTimer.elapsed();
}

void ProtocolErrorMonitor::onModelBuffersCleared()
{
    if (!m_running) return;
    m_pending.active = false;
    m_hasCursor = false;
    m_lastScannedGlobal = 0;
    m_hasLastTrigger = false;
    resetStreamDecoders(m_streamSampleRate > 0.0 ? m_streamSampleRate : 1000000.0);
}

void ProtocolErrorMonitor::onModelDataChanged()
{
    if (!m_running || !m_model) return;
    const bool ringAdvanced = scanRingDelta();
    if (!ringAdvanced)
        scanCompletedCapture();

    const qint64 nowMs = m_sessionTimer.elapsed();
    if (nowMs - m_lastStatsEmitMs >= 250) {
        m_lastStatsEmitMs = nowMs;
        emitStatsNow();
    }
}

void ProtocolErrorMonitor::onWatchdogTick()
{
    if (!m_running || !m_model) return;
    scanRingDelta();

    if (m_pending.active) {
        const int primaryCh = primaryMonitorChannel();
        if (primaryCh >= 0 && primaryCh < m_model->numChannels()) {
            const SpscRingI16 *ring = m_model->channel(primaryCh).ring.get();
            if (ring && ring->available() > 0) {
                const quint64 curEnd = m_pending.indexedSource ? ring->endPoint() : ring->totalWritten();
                const qint64 waitLimitMs = qMax<qint64>(1200, qint64(m_monCfg.postTriggerMs * 3.0) + 200);
                const bool timedOut = (m_sessionTimer.elapsed() - m_pending.createdElapsedMs) >= waitLimitMs;
                if (curEnd >= m_pending.targetEndSample || timedOut)
                    tryFinalizePendingRingCapture(curEnd, timedOut);
            }
        }
    }

    const qint64 nowMs = m_sessionTimer.elapsed();
    if (nowMs - m_lastStatsEmitMs >= 500) {
        m_lastStatsEmitMs = nowMs;
        emitStatsNow();
    }
}

bool ProtocolErrorMonitor::readRingSlice(const SpscRingI16 *ring,
                                         bool indexed,
                                         quint64 startSample,
                                         quint64 count,
                                         qint16 *dst)
{
    if (!ring || !dst || count == 0) return false;
    std::memset(dst, 0, size_t(count) * sizeof(qint16));

    if (indexed) {
        const QVector<SpscRingI16::PointSpan> spans = ring->pointSpans(startSample, startSample + count);
        if (spans.isEmpty()) return false;
        for (const auto &sp : spans) {
            const quint64 off = sp.first - startSample;
            const quint64 len = sp.end - sp.first;
            if (off + len <= count)
                ring->readPoints(dst + off, sp);
        }
        return true;
    }

    const quint64 head = ring->totalWritten();
    const quint64 avail = ring->available();
    const quint64 oldest = (head >= avail) ? (head - avail) : 0ULL;
    const quint64 reqEnd = startSample + count;
    if (reqEnd <= oldest || startSample >= head) return false;

    const quint64 actStart = qMax(startSample, oldest);
    const quint64 actEnd = qMin(reqEnd, head);
    const quint64 actLen = actEnd - actStart;
    const quint64 backOff = head - actEnd;
    const quint32 got = ring->readWindowBack(dst + (actStart - startSample), quint32(actLen), backOff);
    return got > 0;
}

bool ProtocolErrorMonitor::scanRingDelta()
{
    if (!m_model) return false;
    const int nCh = m_model->numChannels();

    // 收集当前协议必需通道
    QVector<int> reqChs;
    if (isGenericBusKind(m_busKind)) {
        reqChs.append(m_busCfg.primaryChannel());
        const int secCh = m_busCfg.secondaryChannel();
        if (secCh >= 0 && !reqChs.contains(secCh))
            reqChs.append(secCh);
    } else if (m_busKind == ProtocolBusKind::Spi) {
        reqChs.append(m_spiCfg.sclkCh);
        if (m_spiCfg.hasMosi()) reqChs.append(m_spiCfg.mosiCh);
        if (m_spiCfg.hasMiso()) reqChs.append(m_spiCfg.misoCh);
        if (m_spiCfg.hasCs())   reqChs.append(m_spiCfg.csCh);
    } else {
        reqChs.append(m_serCfg.chA);
        if (m_serCfg.differential && m_serCfg.chB >= 0) reqChs.append(m_serCfg.chB);
        if (m_serCfg.hasRxBus()) {
            if (m_serCfg.rxChA >= 0) reqChs.append(m_serCfg.rxChA);
            if (m_serCfg.differential && m_serCfg.rxChB >= 0) reqChs.append(m_serCfg.rxChB);
        }
    }
    if (reqChs.isEmpty()) return false;

    const int primaryCh = reqChs.first();
    if (primaryCh < 0 || primaryCh >= nCh) return false;
    const SpscRingI16 *primaryRing = m_model->channel(primaryCh).ring.get();
    if (!primaryRing || primaryRing->available() == 0)
        return false;

    const bool indexed = primaryRing->indexed();
    quint64 commonFirst = 0;
    quint64 commonEnd = std::numeric_limits<quint64>::max();
    for (int ch : reqChs) {
        if (ch < 0 || ch >= nCh) return false;
        const SpscRingI16 *r = m_model->channel(ch).ring.get();
        if (!r || r->available() == 0) return false;
        if (r->indexed() != indexed) return false;
        const quint64 f = indexed ? r->firstPoint() : (r->totalWritten() - r->available());
        const quint64 e = indexed ? r->endPoint() : r->totalWritten();
        commonFirst = qMax(commonFirst, f);
        commonEnd = qMin(commonEnd, e);
    }
    if (commonEnd <= commonFirst) return false;

    double curRate = m_model->channel(primaryCh).sampleRate;
    if (!(curRate > 0.0)) curRate = 1000000.0;

    if (!m_hasCursor || m_indexedMode != indexed ||
        std::fabs(curRate - m_streamSampleRate) > 1.0) {
        m_indexedMode = indexed;
        resetStreamDecoders(curRate);
        m_lastScannedGlobal = commonFirst;
        m_hasCursor = true;
    }

    if (commonEnd < m_lastScannedGlobal) {
        // 环被重置或重新开始采集
        m_pending.active = false;
        m_hasLastTrigger = false;
        resetStreamDecoders(curRate);
        m_lastScannedGlobal = commonFirst;
    } else if (commonFirst > m_lastScannedGlobal) {
        // 出现跳点或环回绕，安全跳过空闲段并前进游标
        if (isGenericBusKind(m_busKind)) {
            decodeGenericBusWindow(true);
            m_busWinA.clear();
            m_busWinB.clear();
            m_busWinStartGlobal = commonFirst;
            m_busCommittedStart = commonFirst;
        } else if (m_busKind == ProtocolBusKind::Spi) {
            m_spiDec.skipStrictIdleGap(commonFirst, m_spiCfg.cpol ? 1 : 0, m_spiCfg.csActiveLow ? 1 : 0);
        } else {
            m_serTxDec.skipStrictMarkGap(commonFirst);
            if (m_serCfg.hasRxBus()) m_serRxDec.skipStrictMarkGap(commonFirst);
        }
        m_lastScannedGlobal = commonFirst;
    }

    if (commonEnd <= m_lastScannedGlobal) {
        if (m_pending.active && commonEnd >= m_pending.targetEndSample)
            tryFinalizePendingRingCapture(commonEnd, false);
        return false;
    }

    // 分块 64K 零分配喂入 SIMD 流式解码器（索引模式下自动跳过网络丢包空洞，避免空洞填 0 触发误报）
    constexpr quint64 kChunk = 65536ULL;
    auto makeChanScale = [this](int ch, double &outScale, double &outOffset, bool &outGnd) {
        const auto &cd = m_model->channel(ch);
        const ChannelConditionParams cp = cd.conditionParams(cd.hwAcCoupled, m_streamSampleRate);
        outGnd = (cp.coupling == CouplingMode::GND);
        outScale = outGnd ? 0.0 : ScopeDsp::effectiveScale(cp);
        outOffset = outGnd ? 0.0 : cp.offsetV;
    };

    auto feedRange = [&](quint64 rangeBegin, quint64 rangeEnd) {
        quint64 pos = rangeBegin;
        while (pos < rangeEnd) {
            const quint64 cnt = qMin<quint64>(kChunk, rangeEnd - pos);

            if (isGenericBusKind(m_busKind)) {
                const int pCh = m_busCfg.primaryChannel();
                const int sCh = m_busCfg.secondaryChannel();
                double scA = 1.0, offA = 0.0;
                bool gndA = false;
                makeChanScale(pCh, scA, offA, gndA);
                if (m_scanBufs[0].size() < size_t(cnt)) m_scanBufs[0].resize(size_t(cnt));
                readRingSlice(m_model->channel(pCh).ring.get(), indexed, pos, cnt, m_scanBufs[0].data());
                if (m_busWinA.isEmpty()) {
                    m_busWinStartGlobal = pos;
                    if (m_busCommittedStart < pos) m_busCommittedStart = pos;
                }
                const int oldSz = m_busWinA.size();
                m_busWinA.resize(oldSz + int(cnt));
                double *dstA = m_busWinA.data() + oldSz;
                for (quint64 k = 0; k < cnt; ++k)
                    dstA[k] = gndA ? 0.0 : (double(m_scanBufs[0][size_t(k)]) * scA + offA);

                if (sCh >= 0 && sCh < nCh) {
                    double scB = 1.0, offB = 0.0;
                    bool gndB = false;
                    makeChanScale(sCh, scB, offB, gndB);
                    if (m_scanBufs[1].size() < size_t(cnt)) m_scanBufs[1].resize(size_t(cnt));
                    readRingSlice(m_model->channel(sCh).ring.get(), indexed, pos, cnt, m_scanBufs[1].data());
                    m_busWinB.resize(oldSz + int(cnt));
                    double *dstB = m_busWinB.data() + oldSz;
                    for (quint64 k = 0; k < cnt; ++k)
                        dstB[k] = gndB ? 0.0 : (double(m_scanBufs[1][size_t(k)]) * scB + offB);
                } else {
                    m_busWinB.clear();
                }
                decodeGenericBusWindow((pos + cnt) >= rangeEnd);
            } else if (m_busKind == ProtocolBusKind::Spi) {
                if (m_scanBufs[0].size() < size_t(cnt)) m_scanBufs[0].resize(size_t(cnt));
                readRingSlice(m_model->channel(m_spiCfg.sclkCh).ring.get(), indexed, pos, cnt, m_scanBufs[0].data());
                SpiBusStreamDecoder::RawChannelSpec sclkSpec{}, mosiSpec{}, misoSpec{}, csSpec{};
                makeChanScale(m_spiCfg.sclkCh, sclkSpec.scale, sclkSpec.offset, sclkSpec.grounded);

                const qint16 *mosiPtr = nullptr;
                if (m_spiCfg.hasMosi()) {
                    if (m_scanBufs[1].size() < size_t(cnt)) m_scanBufs[1].resize(size_t(cnt));
                    readRingSlice(m_model->channel(m_spiCfg.mosiCh).ring.get(), indexed, pos, cnt, m_scanBufs[1].data());
                    makeChanScale(m_spiCfg.mosiCh, mosiSpec.scale, mosiSpec.offset, mosiSpec.grounded);
                    mosiPtr = m_scanBufs[1].data();
                }
                const qint16 *misoPtr = nullptr;
                if (m_spiCfg.hasMiso()) {
                    if (m_scanBufs[2].size() < size_t(cnt)) m_scanBufs[2].resize(size_t(cnt));
                    readRingSlice(m_model->channel(m_spiCfg.misoCh).ring.get(), indexed, pos, cnt, m_scanBufs[2].data());
                    makeChanScale(m_spiCfg.misoCh, misoSpec.scale, misoSpec.offset, misoSpec.grounded);
                    misoPtr = m_scanBufs[2].data();
                }
                const qint16 *csPtr = nullptr;
                if (m_spiCfg.hasCs()) {
                    if (m_scanBufs[3].size() < size_t(cnt)) m_scanBufs[3].resize(size_t(cnt));
                    readRingSlice(m_model->channel(m_spiCfg.csCh).ring.get(), indexed, pos, cnt, m_scanBufs[3].data());
                    makeChanScale(m_spiCfg.csCh, csSpec.scale, csSpec.offset, csSpec.grounded);
                    csPtr = m_scanBufs[3].data();
                }
                m_spiDec.feedRawI16(m_scanBufs[0].data(), sclkSpec,
                                    mosiPtr, mosiSpec,
                                    misoPtr, misoSpec,
                                    csPtr, csSpec,
                                    int(cnt), pos);
                m_spiDec.flushCompactSink();
            } else {
                double scA = 1.0, offA = 0.0;
                bool gndA = false;
                makeChanScale(m_serCfg.chA, scA, offA, gndA);
                if (m_scanBufs[0].size() < size_t(cnt)) m_scanBufs[0].resize(size_t(cnt));
                readRingSlice(m_model->channel(m_serCfg.chA).ring.get(), indexed, pos, cnt, m_scanBufs[0].data());

                if (m_serCfg.differential && m_serCfg.chB >= 0) {
                    double scB = 1.0, offB = 0.0;
                    bool gndB = false;
                    makeChanScale(m_serCfg.chB, scB, offB, gndB);
                    if (m_scanBufs[1].size() < size_t(cnt)) m_scanBufs[1].resize(size_t(cnt));
                    readRingSlice(m_model->channel(m_serCfg.chB).ring.get(), indexed, pos, cnt, m_scanBufs[1].data());
                    m_serTxDec.feedDiffRawI16(m_scanBufs[0].data(), scA, offA,
                                              m_scanBufs[1].data(), scB, offB,
                                              int(cnt), pos);
                } else {
                    m_serTxDec.feedRawI16(m_scanBufs[0].data(), int(cnt), pos, scA, offA);
                }
                m_serTxDec.flushCompactSink();

                if (m_serCfg.hasRxBus() && m_serCfg.rxChA >= 0) {
                    double rScA = 1.0, rOffA = 0.0;
                    bool rGndA = false;
                    makeChanScale(m_serCfg.rxChA, rScA, rOffA, rGndA);
                    if (m_scanBufs[2].size() < size_t(cnt)) m_scanBufs[2].resize(size_t(cnt));
                    readRingSlice(m_model->channel(m_serCfg.rxChA).ring.get(), indexed, pos, cnt, m_scanBufs[2].data());
                    if (m_serCfg.differential && m_serCfg.rxChB >= 0) {
                        double rScB = 1.0, rOffB = 0.0;
                        bool rGndB = false;
                        makeChanScale(m_serCfg.rxChB, rScB, rOffB, rGndB);
                        if (m_scanBufs[3].size() < size_t(cnt)) m_scanBufs[3].resize(size_t(cnt));
                        readRingSlice(m_model->channel(m_serCfg.rxChB).ring.get(), indexed, pos, cnt, m_scanBufs[3].data());
                        m_serRxDec.feedDiffRawI16(m_scanBufs[2].data(), rScA, rOffA,
                                                  m_scanBufs[3].data(), rScB, rOffB,
                                                  int(cnt), pos);
                    } else {
                        m_serRxDec.feedRawI16(m_scanBufs[2].data(), int(cnt), pos, rScA, rOffA);
                    }
                    m_serRxDec.flushCompactSink();
                }
            }

            pos += cnt;
            m_scannedSamples += cnt;
            m_lastScannedGlobal = pos;

            if (m_pending.active && commonEnd >= m_pending.targetEndSample)
                tryFinalizePendingRingCapture(commonEnd, false);
        }
    };

    if (indexed) {
        const QVector<SpscRingI16::PointSpan> spans = primaryRing->pointSpans(m_lastScannedGlobal, commonEnd);
        for (const auto &sp : spans) {
            if (sp.first > m_lastScannedGlobal) {
                if (isGenericBusKind(m_busKind)) {
                    decodeGenericBusWindow(true);
                    m_busWinA.clear();
                    m_busWinB.clear();
                    m_busWinStartGlobal = sp.first;
                    m_busCommittedStart = sp.first;
                } else if (m_busKind == ProtocolBusKind::Spi) {
                    m_spiDec.skipStrictIdleGap(sp.first, m_spiCfg.cpol ? 1 : 0, m_spiCfg.csActiveLow ? 1 : 0);
                } else {
                    m_serTxDec.skipStrictMarkGap(sp.first);
                    if (m_serCfg.hasRxBus()) m_serRxDec.skipStrictMarkGap(sp.first);
                }
                m_lastScannedGlobal = sp.first;
            }
            feedRange(sp.first, sp.end);
        }
        m_lastScannedGlobal = qMax(m_lastScannedGlobal, commonEnd);
    } else {
        feedRange(m_lastScannedGlobal, commonEnd);
    }

    return true;
}

bool ProtocolErrorMonitor::scanCompletedCapture()
{
    if (!m_model) return false;
    const quint64 ver = m_model->dataVersion();
    if (ver == m_lastCompletedVersion) return false;
    m_lastCompletedVersion = ver;

    const auto &completed = m_model->completedCapture();
    if (completed.points <= 0 || completed.sampleRate == 0) return false;

    const int primaryCh = primaryMonitorChannel();
    if (primaryCh < 0 || primaryCh >= m_model->numChannels()) return false;
    const auto &primaryCd = m_model->channel(primaryCh);
    if (primaryCd.samples.size() < completed.points) return false;

    const double rate = double(completed.sampleRate);
    const int nPts = completed.points;
    m_scannedSamples += quint64(nPts);

    auto makeScale = [&](int ch, double &sc, double &off, bool &gnd) {
        const auto &cd = m_model->channel(ch);
        const bool hwAc = (completed.hwAcMask & (1u << ch)) != 0;
        const ChannelConditionParams cp = cd.conditionParams(hwAc, rate);
        gnd = (cp.coupling == CouplingMode::GND);
        sc = gnd ? 0.0 : ScopeDsp::effectiveScale(cp);
        off = gnd ? 0.0 : cp.offsetV;
    };

    bool triggeredThisFrame = false;
    quint64 trigSample = 0;
    QString trigType, trigSummary;

    if (isGenericBusKind(m_busKind)) {
        auto toPhys = [&](int ch) -> QVector<double> {
            if (ch < 0 || ch >= m_model->numChannels()) return {};
            const auto &cd = m_model->channel(ch);
            if (cd.samples.size() < nPts) return {};
            double sc = 1.0, off = 0.0;
            bool gnd = false;
            makeScale(ch, sc, off, gnd);
            QVector<double> v(nPts);
            const qint16 *src = cd.samples.constData();
            for (int i = 0; i < nPts; ++i)
                v[i] = gnd ? 0.0 : (double(src[i]) * sc + off);
            return v;
        };
        const QVector<double> chAV = toPhys(m_busCfg.primaryChannel());
        const int secCh = m_busCfg.secondaryChannel();
        const QVector<double> chBV = (secCh >= 0) ? toPhys(secCh) : QVector<double>();
        BusDecodeResult res;
        switch (m_busKind) {
        case ProtocolBusKind::I2c:
            res = BusProtocolDecoders::decodeI2c(m_busCfg.i2c, rate, 0.0, chAV, chBV);
            break;
        case ProtocolBusKind::Can:
            res = BusProtocolDecoders::decodeCan(m_busCfg.can, rate, 0.0, chAV, chBV);
            break;
        case ProtocolBusKind::Arinc429:
            res = BusProtocolDecoders::decodeArinc429(m_busCfg.a429, rate, 0.0, chAV, chBV);
            break;
        case ProtocolBusKind::Mil1553:
            res = BusProtocolDecoders::decodeMil1553(m_busCfg.m1553, rate, 0.0, chAV, chBV);
            break;
        default:
            break;
        }
        m_decodedItems += quint64(res.frames.size());
        for (const auto &f : res.frames) {
            QString et;
            if (m_monCfg.catchGenericBusErr && f.hasError)
                et = f.statusText.isEmpty() ? QStringLiteral("协议错误") : f.statusText;
            else if (!m_matchPattern.isEmpty() && matchGenericBusFramePattern(f))
                et = QStringLiteral("特征匹配");
            if (et.isEmpty()) continue;
            ++m_detectedErrors;
            if (!triggeredThisFrame) {
                triggeredThisFrame = true;
                trigSample = f.startSample;
                trigType = et;
                trigSummary = QStringLiteral("%1 %2 %3 · %4")
                    .arg(f.typeTag, f.idText, f.dataText, et).simplified();
            }
        }
    } else if (m_busKind == ProtocolBusKind::Spi) {
        SpiBusStreamDecoder dec;
        dec.begin(m_spiCfg, rate, 0.0);
        int mosiPos = 0, misoPos = 0;
        dec.setCompactSinks([&](const CompactSpiWord *words, size_t count) {
            m_decodedItems += quint64(count);
            for (size_t i = 0; i < count; ++i) {
                const auto &cw = words[i];
                QString et;
                if (m_monCfg.catchIncompleteWord && cw.incompleteWord()) et = QStringLiteral("SPI残缺字");
                else if (m_monCfg.catchClkGlitch && cw.clkGlitchWarning()) et = QStringLiteral("SPI时钟毛刺");
                else if (!m_matchPattern.isEmpty()) {
                    if (cw.hasMosi()) {
                        mosiPos = advancePatternMatch(mosiPos, cw.mosiValue, m_matchPattern);
                        if (mosiPos >= m_matchPattern.size()) { et = QStringLiteral("特征匹配"); mosiPos = 0; }
                    }
                    if (et.isEmpty() && cw.hasMiso()) {
                        misoPos = advancePatternMatch(misoPos, cw.misoValue, m_matchPattern);
                        if (misoPos >= m_matchPattern.size()) { et = QStringLiteral("特征匹配"); misoPos = 0; }
                    }
                }
                if (et.isEmpty()) continue;
                ++m_detectedErrors;
                if (!triggeredThisFrame) {
                    triggeredThisFrame = true;
                    trigSample = cw.startSample;
                    trigType = et;
                    const int bits = (cw.bitCount > 0) ? int(cw.bitCount) : m_spiCfg.wordBits;
                    trigSummary = QStringLiteral("Tx#%1 (%2/%3b) · %4")
                        .arg(cw.transactionId + 1u).arg(bits).arg(m_spiCfg.wordBits).arg(et);
                }
            }
        }, nullptr, 0, 0);

        SpiBusStreamDecoder::RawChannelSpec sclkS{}, mosiS{}, misoS{}, csS{};
        makeScale(m_spiCfg.sclkCh, sclkS.scale, sclkS.offset, sclkS.grounded);
        const qint16 *mosiP = nullptr, *misoP = nullptr, *csP = nullptr;
        if (m_spiCfg.hasMosi() && m_model->channel(m_spiCfg.mosiCh).samples.size() >= nPts) {
            makeScale(m_spiCfg.mosiCh, mosiS.scale, mosiS.offset, mosiS.grounded);
            mosiP = m_model->channel(m_spiCfg.mosiCh).samples.constData();
        }
        if (m_spiCfg.hasMiso() && m_model->channel(m_spiCfg.misoCh).samples.size() >= nPts) {
            makeScale(m_spiCfg.misoCh, misoS.scale, misoS.offset, misoS.grounded);
            misoP = m_model->channel(m_spiCfg.misoCh).samples.constData();
        }
        if (m_spiCfg.hasCs() && m_model->channel(m_spiCfg.csCh).samples.size() >= nPts) {
            makeScale(m_spiCfg.csCh, csS.scale, csS.offset, csS.grounded);
            csP = m_model->channel(m_spiCfg.csCh).samples.constData();
        }
        dec.feedRawI16(primaryCd.samples.constData(), sclkS, mosiP, mosiS, misoP, misoS, csP, csS, nPts, 0);
        dec.finish();
    } else {
        auto runBus = [&](int busId, int chA, int chB) {
            if (chA < 0 || chA >= m_model->numChannels()) return;
            const auto &cdA = m_model->channel(chA);
            if (cdA.samples.size() < nPts) return;
            SerialBusStreamDecoder dec;
            dec.begin(busId, m_serCfg, rate, 0.0);
            int patPos = 0;
            dec.setCompactSink([&](const CompactSerialFrame *frames, size_t count) {
                m_decodedItems += quint64(count);
                for (size_t i = 0; i < count; ++i) {
                    const auto &cf = frames[i];
                    QString et;
                    if (m_monCfg.catchBreak && cf.isBreak()) et = QStringLiteral("总线中断(BREAK)");
                    else if (m_monCfg.catchParityErr && cf.parityError()) et = QStringLiteral("校验错误");
                    else if (m_monCfg.catchFramingErr && cf.framingError()) et = QStringLiteral("帧格式错");
                    else if (!m_matchPattern.isEmpty()) {
                        patPos = advancePatternMatch(patPos, cf.value, m_matchPattern);
                        if (patPos >= m_matchPattern.size()) { et = QStringLiteral("特征匹配"); patPos = 0; }
                    }
                    if (et.isEmpty()) continue;
                    ++m_detectedErrors;
                    if (!triggeredThisFrame) {
                        triggeredThisFrame = true;
                        trigSample = cf.startSample;
                        trigType = et;
                        trigSummary = QStringLiteral("%1 %2 · %3")
                            .arg(busId == 1 ? QStringLiteral("RX") : QStringLiteral("TX"),
                                 formatHexValue(cf.value, m_serCfg.dataBits), et);
                    }
                }
            });
            double scA = 1.0, offA = 0.0;
            bool gndA = false;
            makeScale(chA, scA, offA, gndA);
            if (m_serCfg.differential && chB >= 0 && chB < m_model->numChannels() &&
                m_model->channel(chB).samples.size() >= nPts) {
                double scB = 1.0, offB = 0.0;
                bool gndB = false;
                makeScale(chB, scB, offB, gndB);
                dec.feedDiffRawI16(cdA.samples.constData(), scA, offA,
                                   m_model->channel(chB).samples.constData(), scB, offB, nPts, 0);
            } else {
                dec.feedRawI16(cdA.samples.constData(), nPts, 0, scA, offA);
            }
            dec.finish();
        };
        runBus(0, m_serCfg.chA, m_serCfg.chB);
        if (m_serCfg.hasRxBus())
            runBus(1, m_serCfg.rxChA, m_serCfg.rxChB);
    }

    if (triggeredThisFrame) {
        m_streamSampleRate = rate;
        evaluateTrigger(trigSample, trigType, trigSummary, true);
    }
    return true;
}

QVector<int> ProtocolErrorMonitor::collectSaveChannels() const
{
    quint32 mask = isGenericBusKind(m_busKind)
        ? m_busCfg.requiredChannelMask()
        : ((m_busKind == ProtocolBusKind::Spi)
            ? m_spiCfg.requiredChannelMask()
            : m_serCfg.requiredChannelMask());
    if (m_monCfg.saveAllEnabledChannels && m_model)
        mask |= m_model->enabledChannelMask();

    QVector<int> chs;
    const int maxCh = m_model ? m_model->numChannels() : 32;
    for (int c = 0; c < maxCh && c < 32; ++c) {
        if (mask & (1u << c))
            chs.append(c);
    }
    return chs;
}

quint64 ProtocolErrorMonitor::allocateRecordId(const QDateTime &utcNow)
{
    const quint64 base = utcNow.toString(QStringLiteral("yyyyMMddHHmmss")).toULongLong() * 10000ULL;
    quint64 cand = base + quint64(qMax(1, m_nextEventIndex) % 10000);
    if (cand <= m_lastAllocatedRecordId)
        cand = m_lastAllocatedRecordId + 1ULL;
    m_lastAllocatedRecordId = cand;
    return cand;
}

void ProtocolErrorMonitor::tryFinalizePendingRingCapture(quint64 currentEndSample, bool forceTimeout)
{
    if (!m_pending.active || !m_model) return;
    if (!forceTimeout && currentEndSample < m_pending.targetEndSample)
        return;

    const PendingCapture cap = m_pending;
    m_pending.active = false;

    const QVector<int> saveChs = collectSaveChannels();
    if (saveChs.isEmpty()) return;

    const int primaryCh = primaryMonitorChannel();
    const SpscRingI16 *primaryRing = m_model->channel(primaryCh).ring.get();
    if (!primaryRing || primaryRing->available() == 0) return;

    const quint64 ringFirst = cap.indexedSource
        ? primaryRing->firstPoint()
        : (primaryRing->totalWritten() - primaryRing->available());
    const quint64 ringEnd = cap.indexedSource ? primaryRing->endPoint() : primaryRing->totalWritten();

    const quint64 actualStart = qMax(cap.preStartSample, ringFirst);
    const quint64 actualEnd = qMin(cap.targetEndSample, ringEnd);
    if (actualEnd <= actualStart) return;

    // 防止极端配置造成单次拷贝内存过大（封顶 4M 点/通道）
    quint64 sliceCount = actualEnd - actualStart;
    quint64 sliceStart = actualStart;
    constexpr quint64 kMaxSlicePts = 1ULL << 22;
    if (sliceCount > kMaxSlicePts) {
        const quint64 half = kMaxSlicePts / 2ULL;
        sliceStart = (cap.errorGlobalSample > half) ? (cap.errorGlobalSample - half) : actualStart;
        if (sliceStart < actualStart) sliceStart = actualStart;
        sliceCount = qMin(kMaxSlicePts, actualEnd - sliceStart);
    }

    const QDateTime utcNow = cap.wallTime.isValid() ? cap.wallTime.toUTC() : QDateTime::currentDateTimeUtc();
    SaveJob job;
    job.eventIndex = m_nextEventIndex++;
    job.recordId = allocateRecordId(utcNow);
    job.saveRootDir = m_monCfg.saveRootDir;
    job.recordDir = QDir(m_monCfg.saveRootDir).filePath(QString::number(job.recordId));
    job.wallTimeUtc = utcNow;
    job.busKind = m_busKind;
    job.serCfg = m_serCfg;
    job.spiCfg = m_spiCfg;
    job.busCfg = m_busCfg;
    job.monCfg = m_monCfg;
    job.sampleRate = m_streamSampleRate > 0.0 ? m_streamSampleRate : 1000000.0;
    job.errorOffsetSample = (cap.errorGlobalSample >= sliceStart)
        ? qMin<quint64>(cap.errorGlobalSample - sliceStart, sliceCount - 1ULL)
        : 0ULL;
    job.errorType = cap.errorType;
    job.summary = cap.summary;

    job.channels.reserve(saveChs.size());
    for (int ch : saveChs) {
        if (ch < 0 || ch >= m_model->numChannels()) continue;
        const auto &cd = m_model->channel(ch);
        const SpscRingI16 *r = cd.ring.get();
        if (!r) continue;
        ChannelSaveSnapshot snap;
        snap.ch = ch;
        snap.cardRange = cd.cardRange;
        snap.rangeCode = rangeCodeForNominal(cd.rangeVpp, cd.cardRange);
        snap.scaleVPerLsb = VoltageConverter::makeK(cd.rangeVpp, cd.probe > 0.0 ? cd.probe : 1.0, cd.cardRange);
        snap.offsetV = cd.offsetV;
        snap.coupling = couplingToText(cd.coupling);
        snap.impedanceOhm = cd.imp50Ohm ? 50u : 1000000u;
        snap.name = cd.alias.trimmed().isEmpty() ? QStringLiteral("CH%1").arg(ch + 1) : cd.alias.trimmed();
        snap.samples.resize(int(sliceCount));
        readRingSlice(r, cap.indexedSource, sliceStart, sliceCount, snap.samples.data());
        job.channels.append(std::move(snap));
    }
    if (job.channels.isEmpty()) return;

    const bool stopOnHit = m_monCfg.stopAcquisitionOnHit;
    const ProtocolBusKind hitBus = m_busKind;
    dispatchSaveJob(std::move(job));
    if (stopOnHit)
        emit softTriggerStopRequested(hitBus, cap.errorType, cap.summary);
}

void ProtocolErrorMonitor::dispatchFiniteCaptureSave(quint64 errorSample,
                                                     const QString &errorType,
                                                     const QString &summary)
{
    if (!m_model) return;
    const auto &completed = m_model->completedCapture();
    const quint64 totalPts = quint64(qMax(0, completed.points));
    if (totalPts == 0) return;

    const double rate = completed.sampleRate > 0 ? double(completed.sampleRate) : 1000000.0;
    const quint64 prePts = quint64(std::llround(m_monCfg.preTriggerMs * 1e-3 * rate));
    const quint64 postPts = quint64(std::llround(m_monCfg.postTriggerMs * 1e-3 * rate));
    const quint64 sliceStart = (errorSample > prePts) ? (errorSample - prePts) : 0ULL;
    const quint64 sliceEnd = qMin(totalPts, errorSample + qMax<quint64>(16ULL, postPts));
    if (sliceEnd <= sliceStart) return;
    const quint64 sliceCount = sliceEnd - sliceStart;

    const QVector<int> saveChs = collectSaveChannels();
    const QDateTime utcNow = QDateTime::currentDateTimeUtc();

    SaveJob job;
    job.eventIndex = m_nextEventIndex++;
    job.recordId = allocateRecordId(utcNow);
    job.saveRootDir = m_monCfg.saveRootDir;
    job.recordDir = QDir(m_monCfg.saveRootDir).filePath(QString::number(job.recordId));
    job.wallTimeUtc = utcNow;
    job.busKind = m_busKind;
    job.serCfg = m_serCfg;
    job.spiCfg = m_spiCfg;
    job.busCfg = m_busCfg;
    job.monCfg = m_monCfg;
    job.sampleRate = rate;
    job.errorOffsetSample = (errorSample >= sliceStart) ? (errorSample - sliceStart) : 0ULL;
    job.errorType = errorType;
    job.summary = summary;

    for (int ch : saveChs) {
        if (ch < 0 || ch >= m_model->numChannels()) continue;
        const auto &cd = m_model->channel(ch);
        if (quint64(cd.samples.size()) < sliceEnd) continue;
        ChannelSaveSnapshot snap;
        snap.ch = ch;
        snap.cardRange = cd.cardRange;
        snap.rangeCode = rangeCodeForNominal(cd.rangeVpp, cd.cardRange);
        snap.scaleVPerLsb = VoltageConverter::makeK(cd.rangeVpp, cd.probe > 0.0 ? cd.probe : 1.0, cd.cardRange);
        snap.offsetV = cd.offsetV;
        snap.coupling = couplingToText(cd.coupling);
        snap.impedanceOhm = cd.imp50Ohm ? 50u : 1000000u;
        snap.name = cd.alias.trimmed().isEmpty() ? QStringLiteral("CH%1").arg(ch + 1) : cd.alias.trimmed();
        snap.samples.resize(int(sliceCount));
        std::memcpy(snap.samples.data(), cd.samples.constData() + sliceStart, size_t(sliceCount) * sizeof(qint16));
        job.channels.append(std::move(snap));
    }
    if (job.channels.isEmpty()) return;

    const bool stopOnHit = m_monCfg.stopAcquisitionOnHit;
    const ProtocolBusKind hitBus = m_busKind;
    dispatchSaveJob(std::move(job));
    if (stopOnHit)
        emit softTriggerStopRequested(hitBus, errorType, summary);
}

void ProtocolErrorMonitor::dispatchSaveJob(SaveJob &&job)
{
    auto inFlight = m_inFlightSaves;
    inFlight->fetch_add(1, std::memory_order_acq_rel);
    QPointer<ProtocolErrorMonitor> self(this);
    auto jobPtr = std::make_shared<SaveJob>(std::move(job));

    QtConcurrent::run(ScopeThreadPools::backgroundIoPool(), [self, jobPtr, inFlight]() {
        ProtocolErrorEvent ev;
        QString err;
        const bool ok = executeSaveJob(*jobPtr, ev, &err);
        if (self) {
            QMetaObject::invokeMethod(self, [self, ok, ev, err]() {
                if (!self) return;
                if (ok) {
                    self->m_totalSavedBytes += ev.diskBytes;
                    self->m_events.append(ev);
                    emit self->eventCaptured(ev);
                } else {
                    emit self->monitorError(err);
                }
                self->emitStatsNow();
            }, Qt::QueuedConnection);
        }
        inFlight->fetch_sub(1, std::memory_order_acq_rel);
    });
}

bool ProtocolErrorMonitor::executeSaveJob(const SaveJob &job, ProtocolErrorEvent &outEvent, QString *errOut)
{
    if (job.channels.isEmpty() || job.channels.first().samples.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("捕获片段为空");
        return false;
    }

    if (!QDir().mkpath(job.recordDir)) {
        if (errOut) *errOut = QStringLiteral("无法创建异常记录目录：%1").arg(job.recordDir);
        return false;
    }

    quint32 chMask = 0;
    uint8_t cardRange = 0;
    for (const auto &c : job.channels) {
        if (c.ch >= 0 && c.ch < 32)
            chMask |= (1u << c.ch);
        cardRange = c.cardRange;
    }
    const quint32 nPts = quint32(job.channels.first().samples.size());
    const quint32 rateHz = quint32(qMax<long long>(1LL, std::llround(job.sampleRate)));
    const qint64 trigEpochNs = job.wallTimeUtc.toMSecsSinceEpoch() * 1000000LL;
    const qint64 preNs = std::llround(double(job.errorOffsetSample) * 1e9 / job.sampleRate);
    const qint64 startEpochNs = qMax<qint64>(0, trigEpochNs - preNs);
    const QString startIso = formatUtcEpochNsIso(startEpochNs);
    const QString trigIso = formatUtcEpochNsIso(trigEpochNs);
    quint64 totalBytesWritten = 0;

    // 1. 写 seg-00000000.bin (标准 v2 WD22 格式：64B 头 + 65536 点平面分块)
    {
        const QString binPath = QDir(job.recordDir).filePath(QStringLiteral("seg-00000000.bin"));
        QFile bf(binPath);
        if (!bf.open(QIODevice::WriteOnly)) {
            if (errOut) *errOut = QStringLiteral("无法写入 %1: %2").arg(binPath, bf.errorString());
            return false;
        }
        quint8 hdr[64]{};
        std::memcpy(hdr, "WD22", 4);
        qToLittleEndian<quint16>(2, hdr + 4);
        qToLittleEndian<quint16>(64, hdr + 6);
        qToLittleEndian<quint32>(0, hdr + 8);
        qToLittleEndian<quint32>(0, hdr + 12);
        qToLittleEndian<quint64>(job.recordId, hdr + 16);
        qToLittleEndian<quint32>(chMask, hdr + 24);
        qToLittleEndian<quint32>(rateHz, hdr + 28);
        qToLittleEndian<quint64>(0ULL, hdr + 32);
        qToLittleEndian<quint32>(nPts, hdr + 40);
        qToLittleEndian<qint64>(startEpochNs, hdr + 48);
        qToLittleEndian<qint64>(trigEpochNs, hdr + 56);
        if (bf.write(reinterpret_cast<const char *>(hdr), 64) != 64) {
            if (errOut) *errOut = bf.errorString();
            return false;
        }

        constexpr quint32 kBlockPts = 65536u;
        for (quint32 off = 0; off < nPts; off += kBlockPts) {
            const quint32 cnt = qMin(kBlockPts, nPts - off);
            quint8 cntRaw[4];
            qToLittleEndian<quint32>(cnt, cntRaw);
            if (bf.write(reinterpret_cast<const char *>(cntRaw), 4) != 4) {
                if (errOut) *errOut = bf.errorString();
                return false;
            }
            for (const auto &c : job.channels) {
                const qint64 bytes = qint64(cnt) * 2;
                if (bf.write(reinterpret_cast<const char *>(c.samples.constData() + off), bytes) != bytes) {
                    if (errOut) *errOut = bf.errorString();
                    return false;
                }
            }
        }
        bf.close();
        totalBytesWritten += quint64(QFileInfo(binPath).size());
    }

    // 2. 写 seg-00000000.ovw (标准 WDOV 44B 头 + 256 点桶 min/max，保证回放秒开与稀疏剪枝)
    {
        const quint32 bucketPts = SmbOverviewBucketPoints;
        const quint32 bucketCnt = (nPts + bucketPts - 1u) / bucketPts;
        const QString ovwPath = QDir(job.recordDir).filePath(QStringLiteral("seg-00000000.ovw"));
        QFile of(ovwPath);
        if (of.open(QIODevice::WriteOnly)) {
            quint8 oh[44]{};
            std::memcpy(oh, "WDOV", 4);
            qToLittleEndian<quint16>(1, oh + 4);
            qToLittleEndian<quint16>(44, oh + 6);
            qToLittleEndian<quint64>(job.recordId, oh + 8);
            qToLittleEndian<quint32>(0u, oh + 16);
            qToLittleEndian<quint32>(chMask, oh + 20);
            qToLittleEndian<quint64>(0ULL, oh + 24);
            qToLittleEndian<quint32>(nPts, oh + 32);
            qToLittleEndian<quint32>(bucketPts, oh + 36);
            qToLittleEndian<quint32>(bucketCnt, oh + 40);
            of.write(reinterpret_cast<const char *>(oh), 44);

            QVector<qint16> mm(int(bucketCnt * 2u));
            for (const auto &c : job.channels) {
                const qint16 *src = c.samples.constData();
                for (quint32 b = 0; b < bucketCnt; ++b) {
                    const quint32 i0 = b * bucketPts;
                    const quint32 i1 = qMin(nPts, i0 + bucketPts);
                    qint16 mn = 0, mx = 0;
                    ScopeSimd::minMaxI16(src + i0, int(i1 - i0), mn, mx);
                    mm[int(b * 2u)] = mn;
                    mm[int(b * 2u + 1u)] = mx;
                }
                of.write(reinterpret_cast<const char *>(mm.constData()), qint64(mm.size()) * 2);
            }
            of.close();
            totalBytesWritten += quint64(QFileInfo(ovwPath).size());
        }
    }

    // 3. 写 record.json (acq_mode=0 有限定长，trigger.point=errorOffsetSample 使回放 T=0 精准对齐异常点)
    {
        QStringList chJson;
        for (const auto &c : job.channels) {
            QString safeName = c.name;
            safeName.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
            safeName.replace(QLatin1Char('"'), QStringLiteral("\\\""));
            chJson << QStringLiteral(
                "{\"ch\":%1,\"range_code\":%2,\"scale_v_per_lsb\":%3,\"offset_v\":%4,"
                "\"coupling\":\"%5\",\"impedance_ohm\":%6,\"name\":\"%7\"}")
                .arg(c.ch)
                .arg(int(c.rangeCode))
                .arg(c.scaleVPerLsb, 0, 'g', 15)
                .arg(c.offsetV, 0, 'g', 12)
                .arg(c.coupling)
                .arg(c.impedanceOhm)
                .arg(safeName);
        }
        const QString json = QStringLiteral(
            "{\n"
            "  \"schema_version\": 2,\n"
            "  \"record_id\": \"%1\",\n"
            "  \"acquisition\": {\n"
            "    \"acq_mode\": 0,\n"
            "    \"sample_rate_hz\": %2,\n"
            "    \"actual_sample_rate_hz\": %3,\n"
            "    \"channel_mask\": %4,\n"
            "    \"card_range\": %5,\n"
            "    \"trigger_run\": false,\n"
            "    \"configured_points_per_channel\": %6\n"
            "  },\n"
            "  \"trigger\": {\n"
            "    \"mode\": 0,\n"
            "    \"point\": %7,\n"
            "    \"trigger_epoch_ns\": %8,\n"
            "    \"trigger_iso\": \"%9\"\n"
            "  },\n"
            "  \"time\": {\n"
            "    \"time_scale\": \"UTC\",\n"
            "    \"time_source\": \"pc_sync\",\n"
            "    \"start_iso\": \"%10\",\n"
            "    \"start_epoch_ns\": %11\n"
            "  },\n"
            "  \"channels\": [%12]\n"
            "}\n")
            .arg(job.recordId)
            .arg(rateHz)
            .arg(job.sampleRate, 0, 'g', 12)
            .arg(chMask)
            .arg(int(cardRange))
            .arg(nPts)
            .arg(job.errorOffsetSample)
            .arg(trigEpochNs)
            .arg(trigIso)
            .arg(startIso)
            .arg(startEpochNs)
            .arg(chJson.join(QLatin1Char(',')));

        const QString jPath = QDir(job.recordDir).filePath(QStringLiteral("record.json"));
        QFile jf(jPath);
        if (!jf.open(QIODevice::WriteOnly)) {
            if (errOut) *errOut = jf.errorString();
            return false;
        }
        const QByteArray rawJson = json.toUtf8();
        if (jf.write(rawJson) != rawJson.size()) {
            if (errOut) *errOut = jf.errorString();
            return false;
        }
        jf.close();
        totalBytesWritten += quint64(rawJson.size());
    }

    // 4. 写 error_event.json（异常事件上下文元数据）
    {
        QJsonObject evObj;
        evObj.insert(QStringLiteral("event_index"), job.eventIndex);
        evObj.insert(QStringLiteral("record_id"), QString::number(job.recordId));
        evObj.insert(QStringLiteral("captured_utc_iso"), trigIso);
        evObj.insert(QStringLiteral("bus_kind"), busKindCode(job.busKind));
        evObj.insert(QStringLiteral("error_type"), job.errorType);
        evObj.insert(QStringLiteral("summary"), job.summary);
        evObj.insert(QStringLiteral("sample_rate_hz"), job.sampleRate);
        evObj.insert(QStringLiteral("channel_mask"), qint64(chMask));
        evObj.insert(QStringLiteral("saved_points"), qint64(nPts));
        evObj.insert(QStringLiteral("error_offset_sample"), qint64(job.errorOffsetSample));
        evObj.insert(QStringLiteral("pre_ms"), job.monCfg.preTriggerMs);
        evObj.insert(QStringLiteral("post_ms"), job.monCfg.postTriggerMs);
        const QByteArray evBytes = QJsonDocument(evObj).toJson(QJsonDocument::Indented);
        const QString evPath = QDir(job.recordDir).filePath(QStringLiteral("error_event.json"));
        QFile ef(evPath);
        if (ef.open(QIODevice::WriteOnly)) {
            ef.write(evBytes);
            ef.close();
            totalBytesWritten += quint64(evBytes.size());
        }
    }

    // 5. 写 decoded_snippet.csv（对该片段快速离线解码并附带 CSV，方便 Excel 直接审阅）
    {
        auto findSnap = [&](int ch) -> const ChannelSaveSnapshot * {
            for (const auto &c : job.channels) {
                if (c.ch == ch) return &c;
            }
            return nullptr;
        };
        const double baseTimeMs = -double(job.errorOffsetSample) * 1000.0 / job.sampleRate;
        const QString csvPath = QDir(job.recordDir).filePath(QStringLiteral("decoded_snippet.csv"));
        QFile cf(csvPath);
        if (cf.open(QIODevice::WriteOnly)) {
            QByteArray out("\xEF\xBB\xBF");
            auto toPhys = [&](int ch) -> QVector<double> {
                const auto *s = findSnap(ch);
                if (!s) return {};
                QVector<double> v(s->samples.size());
                for (int i = 0; i < s->samples.size(); ++i)
                    v[i] = double(s->samples.at(i)) * s->scaleVPerLsb + s->offsetV;
                return v;
            };
            if (isGenericBusKind(job.busKind)) {
                const QVector<double> chAV = toPhys(job.busCfg.primaryChannel());
                const int secCh = job.busCfg.secondaryChannel();
                const QVector<double> chBV = (secCh >= 0) ? toPhys(secCh) : QVector<double>();
                BusDecodeResult r;
                switch (job.busKind) {
                case ProtocolBusKind::I2c:
                    r = BusProtocolDecoders::decodeI2c(job.busCfg.i2c, job.sampleRate, baseTimeMs, chAV, chBV);
                    break;
                case ProtocolBusKind::Can:
                    r = BusProtocolDecoders::decodeCan(job.busCfg.can, job.sampleRate, baseTimeMs, chAV, chBV);
                    break;
                case ProtocolBusKind::Arinc429:
                    r = BusProtocolDecoders::decodeArinc429(job.busCfg.a429, job.sampleRate, baseTimeMs, chAV, chBV);
                    break;
                case ProtocolBusKind::Mil1553:
                    r = BusProtocolDecoders::decodeMil1553(job.busCfg.m1553, job.sampleRate, baseTimeMs, chAV, chBV);
                    break;
                default:
                    break;
                }
                out.append(QStringLiteral("序号,相对异常时刻(ms),类型,地址/ID,数据,详情,状态\r\n").toUtf8());
                for (int i = 0; i < r.frames.size(); ++i) {
                    const auto &f = r.frames.at(i);
                    out.append(QByteArray::number(i + 1));
                    out.append(',');
                    out.append(QByteArray::number(f.startTimeMs, 'f', 6));
                    out.append(",\"");
                    out.append(csvEscape(f.typeTag));
                    out.append("\",\"");
                    out.append(csvEscape(f.idText));
                    out.append("\",\"");
                    out.append(csvEscape(f.dataText));
                    out.append("\",\"");
                    out.append(csvEscape(f.detailText));
                    out.append("\",\"");
                    out.append(csvEscape(f.statusText));
                    out.append("\"\r\n");
                }
            } else if (job.busKind == ProtocolBusKind::Spi) {
                const SpiDecodeResult r = SpiDecoder::decodeBuffer(
                    job.spiCfg, job.sampleRate, baseTimeMs,
                    toPhys(job.spiCfg.sclkCh),
                    job.spiCfg.hasMosi() ? toPhys(job.spiCfg.mosiCh) : QVector<double>(),
                    job.spiCfg.hasMiso() ? toPhys(job.spiCfg.misoCh) : QVector<double>(),
                    job.spiCfg.hasCs() ? toPhys(job.spiCfg.csCh) : QVector<double>());
                out.append(QStringLiteral("序号,事务#,相对异常时刻(ms),位宽,MOSI,MISO,ASCII,状态\r\n").toUtf8());
                for (int i = 0; i < r.words.size(); ++i) {
                    const auto &w = r.words.at(i);
                    out.append(QByteArray::number(i + 1));
                    out.append(',');
                    out.append(QByteArray::number(w.transactionId + 1));
                    out.append(',');
                    out.append(QByteArray::number(w.startTimeMs, 'f', 6));
                    out.append(',');
                    out.append(QByteArray::number(w.bitCount));
                    out.append(",\"");
                    out.append(csvEscape(w.hasMosi ? w.formatMosi(SerialDisplayRadix::Hex, job.spiCfg.wordBits) : QStringLiteral("-")));
                    out.append("\",\"");
                    out.append(csvEscape(w.hasMiso ? w.formatMiso(SerialDisplayRadix::Hex, job.spiCfg.wordBits) : QStringLiteral("-")));
                    out.append("\",\"");
                    out.append(csvEscape(w.asciiPairText(job.spiCfg.wordBits)));
                    out.append("\",\"");
                    out.append(csvEscape(w.statusText()));
                    out.append("\"\r\n");
                }
            } else {
                const SerialDecodeResult r = SerialDecoder::decodeBuffer(
                    job.serCfg, job.sampleRate, baseTimeMs,
                    toPhys(job.serCfg.chA),
                    job.serCfg.differential ? toPhys(job.serCfg.chB) : QVector<double>(),
                    job.serCfg.hasRxBus() ? toPhys(job.serCfg.rxChA) : QVector<double>(),
                    (job.serCfg.hasRxBus() && job.serCfg.differential) ? toPhys(job.serCfg.rxChB) : QVector<double>());
                out.append(QStringLiteral("序号,相对异常时刻(ms),总线,HEX,DEC,ASCII,状态\r\n").toUtf8());
                for (int i = 0; i < r.frames.size(); ++i) {
                    const auto &f = r.frames.at(i);
                    out.append(QByteArray::number(i + 1));
                    out.append(',');
                    out.append(QByteArray::number(f.startTimeMs, 'f', 6));
                    out.append(',');
                    out.append(f.busLabel(job.serCfg.protocol).toUtf8());
                    out.append(",0x");
                    out.append(f.formatValue(SerialDisplayRadix::Hex, job.serCfg.dataBits).toUtf8());
                    out.append(',');
                    out.append(QByteArray::number(f.value));
                    out.append(",\"");
                    out.append(csvEscape(f.asciiChar()));
                    out.append("\",\"");
                    out.append(csvEscape(f.statusText()));
                    out.append("\"\r\n");
                }
            }
            cf.write(out);
            cf.close();
            totalBytesWritten += quint64(out.size());
        }
    }

    // 6. 最后写 record.end（作为原子完成标记，供 listSmbRecords / openSmbReplay 识别为完整记录）
    {
        const QString endPath = QDir(job.recordDir).filePath(QStringLiteral("record.end"));
        QFile ef(endPath);
        if (!ef.open(QIODevice::WriteOnly)) {
            if (errOut) *errOut = ef.errorString();
            return false;
        }
        quint8 endBytes[24]{};
        qToLittleEndian<quint64>(job.recordId, endBytes);
        qToLittleEndian<qint32>(0, endBytes + 8);
        qToLittleEndian<quint32>(1u, endBytes + 12);
        qToLittleEndian<quint64>(quint64(nPts), endBytes + 16);
        if (ef.write(reinterpret_cast<const char *>(endBytes), 24) != 24) {
            if (errOut) *errOut = ef.errorString();
            return false;
        }
        ef.close();
        totalBytesWritten += 24ULL;
    }

    // 7. 追加到总目录的 error_monitor_log.csv
    {
        QMutexLocker lk(&g_masterLogMutex);
        const QString logPath = QDir(job.saveRootDir).filePath(QStringLiteral("error_monitor_log.csv"));
        const bool existed = QFileInfo::exists(logPath) && QFileInfo(logPath).size() > 0;
        QFile lf(logPath);
        if (lf.open(QIODevice::WriteOnly | QIODevice::Append)) {
            if (!existed) {
                lf.write("\xEF\xBB\xBF");
                lf.write(QStringLiteral("事件#,捕获时间,总线,异常类型,异常摘要,采样率(Hz),点数,通道掩码,记录ID,保存目录\r\n").toUtf8());
            }
            const QString localTime = job.wallTimeUtc.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
            QByteArray row;
            row.append(QByteArray::number(job.eventIndex));
            row.append(',');
            row.append(localTime.toUtf8());
            row.append(',');
            row.append(busKindCode(job.busKind).toUtf8());
            row.append(",\"");
            row.append(csvEscape(job.errorType));
            row.append("\",\"");
            row.append(csvEscape(job.summary));
            row.append("\",");
            row.append(QByteArray::number(job.sampleRate, 'f', 1));
            row.append(',');
            row.append(QByteArray::number(nPts));
            row.append(",0x");
            row.append(QByteArray::number(chMask, 16).toUpper());
            row.append(',');
            row.append(QByteArray::number(job.recordId));
            row.append(",\"");
            row.append(csvEscape(QDir::toNativeSeparators(job.recordDir)));
            row.append("\"\r\n");
            lf.write(row);
            lf.close();
        }
    }

    outEvent.eventIndex = job.eventIndex;
    outEvent.recordId = job.recordId;
    outEvent.wallTime = job.wallTimeUtc.toLocalTime();
    outEvent.busKind = job.busKind;
    outEvent.errorType = job.errorType;
    outEvent.summary = job.summary;
    outEvent.sampleRate = job.sampleRate;
    outEvent.savedChannelMask = chMask;
    outEvent.savedPoints = quint64(nPts);
    outEvent.errorOffsetSample = job.errorOffsetSample;
    outEvent.recordDir = job.recordDir;
    outEvent.diskBytes = totalBytesWritten;
    return true;
}

bool ProtocolErrorMonitor::exportSessionLogCsv(const QString &filePath, QString *errOut) const
{
    if (filePath.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("输出路径为空");
        return false;
    }
    if (m_events.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("当前尚无已捕获的异常事件可导出");
        return false;
    }
    QSaveFile f(filePath);
    if (!f.open(QIODevice::WriteOnly)) {
        if (errOut) *errOut = f.errorString();
        return false;
    }
    QByteArray out("\xEF\xBB\xBF");
    out.append(QStringLiteral("事件#,捕获时间,总线,异常类型,异常摘要,采样率(Hz),点数,通道掩码,记录ID,保存目录\r\n").toUtf8());
    for (const auto &ev : m_events) {
        out.append(QByteArray::number(ev.eventIndex));
        out.append(',');
        out.append(ev.wallTime.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")).toUtf8());
        out.append(',');
        out.append(busKindCode(ev.busKind).toUtf8());
        out.append(",\"");
        out.append(csvEscape(ev.errorType));
        out.append("\",\"");
        out.append(csvEscape(ev.summary));
        out.append("\",");
        out.append(QByteArray::number(ev.sampleRate, 'f', 1));
        out.append(',');
        out.append(QByteArray::number(ev.savedPoints));
        out.append(",0x");
        out.append(QByteArray::number(ev.savedChannelMask, 16).toUpper());
        out.append(',');
        out.append(QByteArray::number(ev.recordId));
        out.append(",\"");
        out.append(csvEscape(QDir::toNativeSeparators(ev.recordDir)));
        out.append("\"\r\n");
    }
    if (f.write(out) != out.size() || !f.commit()) {
        if (errOut) *errOut = f.errorString();
        return false;
    }
    return true;
}

bool ProtocolErrorMonitor::injectSimulatedError(WaveformModel *model, QString *errOut)
{
    if (!model || !model->ringsAllowed()) {
        if (errOut) *errOut = QStringLiteral("波形模型无效或未启用实时环形缓冲");
        return false;
    }
    const int nCh = model->numChannels();
    const double preMs = qBound(2.0, m_monCfg.preTriggerMs, 15.0);
    const double postMs = qBound(4.0, m_monCfg.postTriggerMs, 25.0);
    const double totalMs = preMs + postMs + 8.0;

    if (isGenericBusKind(m_busKind)) {
        if (!m_busCfg.isValid(nCh)) {
            if (errOut) {
                *errOut = QStringLiteral("%1 通道映射无效")
                    .arg(BusProtocolDecoders::busDisplayName(m_busKind));
            }
            return false;
        }
        double sampleRate = 2000000.0;
        double rangeVpp = 5.0;
        QVector<double> vA, vB;
        double idleA = 3.3, idleB = 3.3;
        const int chA = m_busCfg.primaryChannel();
        const int chB = m_busCfg.secondaryChannel();

        if (m_busKind == ProtocolBusKind::I2c) {
            sampleRate = 2000000.0;
            rangeVpp = 5.0;
            QVector<BusProtocolDecoders::I2cSynthTx> txs;
            {
                BusProtocolDecoders::I2cSynthTx t;
                t.address = 0x50;
                t.isRead = false;
                t.data = {0x10, 0xA5};
                txs.append(t);
            }
            {
                BusProtocolDecoders::I2cSynthTx t;
                t.address = 0x51;
                t.isRead = false;
                t.nackAddress = true;
                txs.append(t);
            }
            {
                BusProtocolDecoders::I2cSynthTx t;
                t.address = 0x50;
                t.isRead = true;
                t.data = {0x3C};
                txs.append(t);
            }
            BusProtocolDecoders::synthesizeI2cWaveform(txs, 100000.0, sampleRate, vA, vB);
            idleA = 3.3;
            idleB = 3.3;
        } else if (m_busKind == ProtocolBusKind::Can) {
            const int br = qMax(10000, m_busCfg.can.bitrate);
            sampleRate = qBound(1000000.0, double(br) * 10.0, 20000000.0);
            rangeVpp = 5.0;
            QVector<BusProtocolDecoders::CanSynthFrame> frs;
            {
                BusProtocolDecoders::CanSynthFrame f;
                f.id = 0x123;
                f.data = {0x11, 0x22};
                frs.append(f);
            }
            {
                BusProtocolDecoders::CanSynthFrame f;
                f.id = 0x245;
                f.data = {0xDE, 0xAD};
                f.corruptCrc = true;
                frs.append(f);
            }
            {
                BusProtocolDecoders::CanSynthFrame f;
                f.id = 0x300;
                f.data = {0x55};
                frs.append(f);
            }
            BusProtocolDecoders::synthesizeCanWaveform(
                frs, br, sampleRate, m_busCfg.can.differential, vA, vB);
            if (!m_busCfg.can.differential && m_busCfg.can.invertLogic) {
                for (double &v : vA) v = 3.3 - v;
            }
            idleA = vA.isEmpty() ? (m_busCfg.can.differential ? 2.5 : 3.3) : vA.last();
            idleB = vB.isEmpty() ? 2.5 : vB.last();
        } else if (m_busKind == ProtocolBusKind::Arinc429) {
            const int br = qMax(12500, m_busCfg.a429.bitrate);
            sampleRate = qBound(500000.0, double(br) * 12.0, 10000000.0);
            rangeVpp = 10.0;
            QVector<BusProtocolDecoders::Arinc429WordSpec> words;
            {
                BusProtocolDecoders::Arinc429WordSpec w;
                w.labelOctal = 0203;
                w.data = 0x05000u;
                w.ssm = 3;
                w.oddParity = m_busCfg.a429.oddParity;
                words.append(w);
            }
            {
                BusProtocolDecoders::Arinc429WordSpec w;
                w.labelOctal = 0310;
                w.data = 0x155AAu;
                w.ssm = 3;
                w.oddParity = m_busCfg.a429.oddParity;
                w.corruptParity = true;
                words.append(w);
            }
            BusProtocolDecoders::synthesizeArinc429Waveform(
                words, br, sampleRate, m_busCfg.a429.differential, vA, vB);
            idleA = 0.0;
            idleB = 0.0;
        } else if (m_busKind == ProtocolBusKind::Mil1553) {
            const int br = qMax(100000, m_busCfg.m1553.bitrate);
            sampleRate = qBound(5000000.0, double(br) * 10.0, 20000000.0);
            rangeVpp = 10.0;
            QVector<BusProtocolDecoders::Mil1553WordSpec> words;
            {
                BusProtocolDecoders::Mil1553WordSpec cmd;
                cmd.kind = BusProtocolDecoders::Mil1553WordKind::Command;
                cmd.payload16 = BusProtocolDecoders::packMil1553Command(3, true, 1, 1);
                cmd.gapAfterUs = 6.0;
                words.append(cmd);

                BusProtocolDecoders::Mil1553WordSpec sts;
                sts.kind = BusProtocolDecoders::Mil1553WordKind::Status;
                sts.payload16 = quint16(3u << 11);
                words.append(sts);

                BusProtocolDecoders::Mil1553WordSpec dat;
                dat.kind = BusProtocolDecoders::Mil1553WordKind::Data;
                dat.payload16 = 0x1234u;
                dat.gapAfterUs = 24.0;
                words.append(dat);
            }
            {
                BusProtocolDecoders::Mil1553WordSpec cmd;
                cmd.kind = BusProtocolDecoders::Mil1553WordKind::Command;
                cmd.payload16 = BusProtocolDecoders::packMil1553Command(5, true, 2, 1);
                cmd.gapAfterUs = 16.0; // > 12 us 标准上限，触发 RT 响应超时 + 奇偶错误
                words.append(cmd);

                BusProtocolDecoders::Mil1553WordSpec sts;
                sts.kind = BusProtocolDecoders::Mil1553WordKind::Status;
                sts.payload16 = quint16(5u << 11);
                sts.corruptParity = true;
                words.append(sts);

                BusProtocolDecoders::Mil1553WordSpec dat;
                dat.kind = BusProtocolDecoders::Mil1553WordKind::Data;
                dat.payload16 = 0xBEEFu;
                words.append(dat);
            }
            BusProtocolDecoders::synthesizeMil1553Waveform(
                words, br, sampleRate, m_busCfg.m1553.differential, vA, vB);
            idleA = 0.0;
            idleB = 0.0;
        }

        const int prePad = int(std::llround(preMs * 1e-3 * sampleRate));
        const int postPad = int(std::llround((postMs + 4.0) * 1e-3 * sampleRate));
        const int totalPts = prePad + vA.size() + postPad;

        auto padAndConvert = [&](int ch, const QVector<double> &core, double idleV, QVector<qint16> &dst) {
            auto &cd = model->channelWritable(ch);
            cd.sampleRate = sampleRate;
            cd.rangeVpp = rangeVpp;
            cd.cardRange = 0;
            cd.probe = 1.0;
            cd.offsetV = 0.0;
            cd.coupling = CouplingMode::DC;
            cd.inverted = false;
            model->setChannelEnabled(ch, true);
            model->setChannelVisible(ch, true);
            const double scale = VoltageConverter::makeK(cd.rangeVpp, 1.0, cd.cardRange);
            const qint16 idleRaw = clampVoltToI16(idleV, scale, 0.0);
            dst.fill(idleRaw, totalPts);
            for (int i = 0; i < core.size(); ++i)
                dst[prePad + i] = clampVoltToI16(core.at(i), scale, 0.0);
        };

        QVector<int> activeChs;
        QVector<QVector<qint16>> rawChs;
        if (chA >= 0 && chA < nCh) {
            QVector<qint16> bufA;
            padAndConvert(chA, vA, idleA, bufA);
            activeChs.append(chA);
            rawChs.append(std::move(bufA));
        }
        if (chB >= 0 && chB < nCh && !vB.isEmpty()) {
            QVector<qint16> bufB;
            padAndConvert(chB, vB, idleB, bufB);
            activeChs.append(chB);
            rawChs.append(std::move(bufB));
        }

        const quint64 coolPts = quint64(std::llround((m_monCfg.cooldownMs + 50.0) * 1e-3 * sampleRate));
        quint64 basePt = 0;
        const quint32 capPts = nextPow2(quint64(totalPts) * 4ULL);
        for (int ch : activeChs) {
            SpscRingI16 *r = model->ensureChannelRing(ch, capPts);
            if (r && r->available() > 0)
                basePt = qMax(basePt, r->indexed() ? r->endPoint() : r->totalWritten());
        }
        if (basePt > 0) basePt += coolPts;

        quint32 mask = 0;
        for (int i = 0; i < activeChs.size(); ++i) {
            const int ch = activeChs.at(i);
            mask |= (1u << ch);
            SpscRingI16 *r = model->ensureChannelRing(ch, capPts);
            if (!r) return false;
            r->writeAt(rawChs.at(i).constData(), quint32(totalPts), basePt);
        }
        model->notifyDataArrived(mask, basePt, basePt + quint64(totalPts));
        return true;
    }

    if (m_busKind == ProtocolBusKind::Spi) {
        if (!m_spiCfg.isChannelConfigValid(nCh)) {
            if (errOut) *errOut = QStringLiteral("SPI 通道映射无效");
            return false;
        }
        const double sampleRate = 2000000.0; // 2 MSa/s，200 kHz SCLK -> 10 点/时钟，轻量流畅
        const double sclkHz = 200000.0;
        const int wordBits = qBound(4, m_spiCfg.wordBits, 32);
        const int truncBits = qMax(1, wordBits - 3);
        QVector<SpiDecoder::SpiSynthTransaction> txs;
        {
            SpiDecoder::SpiSynthTransaction t;
            t.mosiWords = {0x55u, 0xAAu, 0x12u};
            t.misoWords = {0xA1u, 0xB2u, 0xC3u};
            txs.append(t);
        }
        {
            SpiDecoder::SpiSynthTransaction t;
            t.mosiWords = {0x34u, 0xE7u};
            t.misoWords = {0x99u, 0xEEu};
            t.truncateLastWordBits = m_monCfg.catchIncompleteWord ? truncBits : 0;
            txs.append(t);
        }
        {
            SpiDecoder::SpiSynthTransaction t;
            t.mosiWords = {0x78u, 0x9Au};
            t.misoWords = {0x11u, 0x22u};
            txs.append(t);
        }

        QVector<double> vSclk, vMosi, vMiso, vCs;
        const bool injectGlitch = !m_monCfg.catchIncompleteWord && m_monCfg.catchClkGlitch;
        SpiDecoder::synthesizeTestWaveform(m_spiCfg, txs, sclkHz, sampleRate,
                                           vSclk, vMosi, vMiso, vCs, injectGlitch);

        // 前后补齐空闲段以确保 pre/post 窗口充足
        const int prePad = int(std::llround(preMs * 1e-3 * sampleRate));
        const int postPad = int(std::llround((postMs + 4.0) * 1e-3 * sampleRate));
        const int totalPts = prePad + vSclk.size() + postPad;
        const double idleSclk = m_spiCfg.cpol ? 3.3 : 0.0;
        const double idleCs = m_spiCfg.csActiveLow ? 3.3 : 0.0;

        auto padAndConvert = [&](int ch, const QVector<double> &core, double idleV, QVector<qint16> &dst) {
            auto &cd = model->channelWritable(ch);
            cd.sampleRate = sampleRate;
            cd.rangeVpp = 5.0;
            cd.cardRange = 0;
            cd.probe = 1.0;
            cd.offsetV = 0.0;
            cd.coupling = CouplingMode::DC;
            cd.inverted = false;
            model->setChannelEnabled(ch, true);
            model->setChannelVisible(ch, true);
            const double scale = VoltageConverter::makeK(cd.rangeVpp, 1.0, cd.cardRange);
            const qint16 idleRaw = clampVoltToI16(idleV, scale, 0.0);
            dst.fill(idleRaw, totalPts);
            for (int i = 0; i < core.size(); ++i)
                dst[prePad + i] = clampVoltToI16(core.at(i), scale, 0.0);
        };

        QVector<int> activeChs;
        QVector<QVector<qint16>> rawChs;
        auto addCh = [&](int ch, const QVector<double> &core, double idleV) {
            if (ch < 0 || ch >= nCh) return;
            QVector<qint16> buf;
            padAndConvert(ch, core, idleV, buf);
            activeChs.append(ch);
            rawChs.append(std::move(buf));
        };
        addCh(m_spiCfg.sclkCh, vSclk, idleSclk);
        if (m_spiCfg.hasMosi()) addCh(m_spiCfg.mosiCh, vMosi, 0.0);
        if (m_spiCfg.hasMiso()) addCh(m_spiCfg.misoCh, vMiso, 0.0);
        if (m_spiCfg.hasCs())   addCh(m_spiCfg.csCh, vCs, idleCs);

        // 连续写入到环（加 cooldown 间隔偏移确保连续多次点击“模拟测试”每次都命中）
        const quint64 coolPts = quint64(std::llround((m_monCfg.cooldownMs + 50.0) * 1e-3 * sampleRate));
        quint64 basePt = 0;
        for (int ch : activeChs) {
            SpscRingI16 *r = model->ensureChannelRing(ch, nextPow2(quint64(totalPts) * 4ULL));
            if (r && r->available() > 0)
                basePt = qMax(basePt, r->indexed() ? r->endPoint() : r->totalWritten());
        }
        if (basePt > 0) basePt += coolPts;

        quint32 mask = 0;
        for (int i = 0; i < activeChs.size(); ++i) {
            const int ch = activeChs.at(i);
            mask |= (1u << ch);
            SpscRingI16 *r = model->ensureChannelRing(ch, nextPow2(quint64(totalPts) * 4ULL));
            r->writeAt(rawChs.at(i).constData(), quint32(totalPts), basePt);
        }
        model->notifyDataArrived(mask, basePt, basePt + quint64(totalPts));
        return true;
    }

    // Serial 模拟错误注入（支持 UART TTL / RS-232 / RS-485 / RS-422）
    if (m_serCfg.chA < 0 || m_serCfg.chA >= nCh) {
        if (errOut) *errOut = QStringLiteral("串口通道无效");
        return false;
    }
    const double sampleRate = qBound(200000.0, double(qMax(1200, m_serCfg.baudRate)) * 16.0, 2000000.0);
    const double errAtMs = preMs + 3.0;
    const bool useParityErr = m_monCfg.catchParityErr && (m_serCfg.parity != SerialParity::None);
    const bool useBreak = !useParityErr && m_monCfg.catchBreak && !m_monCfg.catchFramingErr;

    QVector<double> busV;
    synthSerialTestWave(m_serCfg, sampleRate, totalMs, errAtMs, useParityErr, useBreak, busV);
    const int totalPts = busV.size();

    QVector<int> activeChs;
    QVector<QVector<qint16>> rawChs;
    auto pushSerCh = [&](int ch, const QVector<double> &volts) {
        if (ch < 0 || ch >= nCh) return;
        auto &cd = model->channelWritable(ch);
        cd.sampleRate = sampleRate;
        cd.rangeVpp = (m_serCfg.protocol == SerialProtocol::Rs232) ? 10.0 : 5.0;
        cd.cardRange = 0;
        cd.probe = 1.0;
        cd.offsetV = 0.0;
        cd.coupling = CouplingMode::DC;
        cd.inverted = false;
        model->setChannelEnabled(ch, true);
        model->setChannelVisible(ch, true);
        const double scale = VoltageConverter::makeK(cd.rangeVpp, 1.0, cd.cardRange);
        QVector<qint16> raw(totalPts);
        for (int i = 0; i < totalPts; ++i)
            raw[i] = clampVoltToI16(volts.at(i), scale, 0.0);
        activeChs.append(ch);
        rawChs.append(std::move(raw));
    };

    if (m_serCfg.differential && m_serCfg.chB >= 0 && m_serCfg.chB < nCh) {
        QVector<double> posV(totalPts), negV(totalPts);
        for (int i = 0; i < totalPts; ++i) {
            posV[i] = 2.5 + 0.5 * busV.at(i);
            negV[i] = 2.5 - 0.5 * busV.at(i);
        }
        pushSerCh(m_serCfg.chA, posV);
        pushSerCh(m_serCfg.chB, negV);
        if (m_serCfg.hasRxBus() && m_serCfg.rxChA >= 0 && m_serCfg.rxChB >= 0) {
            QVector<double> idlePos(totalPts, 3.75), idleNeg(totalPts, 1.25);
            pushSerCh(m_serCfg.rxChA, idlePos);
            pushSerCh(m_serCfg.rxChB, idleNeg);
        }
    } else {
        pushSerCh(m_serCfg.chA, busV);
    }

    const quint64 coolPts = quint64(std::llround((m_monCfg.cooldownMs + 50.0) * 1e-3 * sampleRate));
    quint64 basePt = 0;
    for (int ch : activeChs) {
        SpscRingI16 *r = model->ensureChannelRing(ch, nextPow2(quint64(totalPts) * 4ULL));
        if (r && r->available() > 0)
            basePt = qMax(basePt, r->indexed() ? r->endPoint() : r->totalWritten());
    }
    if (basePt > 0) basePt += coolPts;

    quint32 mask = 0;
    for (int i = 0; i < activeChs.size(); ++i) {
        const int ch = activeChs.at(i);
        mask |= (1u << ch);
        SpscRingI16 *r = model->ensureChannelRing(ch, nextPow2(quint64(totalPts) * 4ULL));
        r->writeAt(rawChs.at(i).constData(), quint32(totalPts), basePt);
    }
    model->notifyDataArrived(mask, basePt, basePt + quint64(totalPts));
    return true;
}

bool ProtocolErrorMonitor::waitForPendingSaves(int timeoutMs) const
{
    QElapsedTimer t;
    t.start();
    while (m_inFlightSaves && m_inFlightSaves->load(std::memory_order_acquire) > 0) {
        if (timeoutMs >= 0 && t.elapsed() >= timeoutMs)
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return true;
}

void ProtocolErrorMonitor::emitStatsNow()
{
    emit statsUpdated(currentStats());
}
