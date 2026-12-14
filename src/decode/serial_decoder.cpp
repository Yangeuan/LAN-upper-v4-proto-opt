#include "serial_decoder.h"

#include "scope_simd.h"
#include "smb_protocol_engine.h"
#include "voltageconverter.h"

#include <QSet>
#include <algorithm>
#include <cmath>
#include <limits>
#include <thread>

void SerialDecoderConfig::applyProtocolPreset(SerialProtocol proto)
{
    protocol = proto;
    switch (proto) {
    case SerialProtocol::UartTtl:
        differential = false;
        thresholdV = 1.65;
        hysteresisV = 0.20;
        invertLogic = false;
        break;
    case SerialProtocol::Rs232:
        differential = false;
        thresholdV = 0.0;
        hysteresisV = 0.50;
        invertLogic = true; // RS-232 负电平为 Mark(1)，正电平为 Space(0)
        break;
    case SerialProtocol::Rs485:
        differential = false;
        thresholdV = 0.0;
        hysteresisV = 0.20;
        invertLogic = false;
        break;
    case SerialProtocol::Rs422:
        differential = false;
        enableRx = false;
        thresholdV = 0.0;
        hysteresisV = 0.20;
        invertLogic = false;
        break;
    }
}

quint32 SerialDecoderConfig::requiredChannelMask() const
{
    quint32 mask = 0;
    if (chA >= 0 && chA < 32) mask |= (1u << chA);
    if (differential && chB >= 0 && chB < 32) mask |= (1u << chB);
    if (hasRxBus()) {
        if (rxChA >= 0 && rxChA < 32) mask |= (1u << rxChA);
        if (differential && rxChB >= 0 && rxChB < 32) mask |= (1u << rxChB);
    }
    return mask;
}

QString SerialDecodedFrame::busLabel(SerialProtocol proto) const
{
    if (proto == SerialProtocol::Rs422)
        return busId == 1 ? QStringLiteral("RX") : QStringLiteral("TX");
    if (proto == SerialProtocol::Rs485)
        return QStringLiteral("485");
    return QStringLiteral("BUS");
}

QString SerialDecodedFrame::asciiChar() const
{
    const quint8 b = static_cast<quint8>(value & 0xFFu);
    if (b >= 0x20 && b <= 0x7E) return QString(QChar(b));
    if (b == '\r') return QStringLiteral("\\r");
    if (b == '\n') return QStringLiteral("\\n");
    if (b == '\t') return QStringLiteral("\\t");
    return QStringLiteral(".");
}

QString SerialDecodedFrame::formatValue(SerialDisplayRadix radix, int dataBits) const
{
    const int hexWidth = dataBits > 8 ? 3 : 2;
    switch (radix) {
    case SerialDisplayRadix::Hex:
        return QStringLiteral("%1").arg(value, hexWidth, 16, QLatin1Char('0')).toUpper();
    case SerialDisplayRadix::Ascii: {
        const quint8 b = static_cast<quint8>(value & 0xFFu);
        if (b >= 0x20 && b <= 0x7E)
            return QStringLiteral("'%1'").arg(QChar(b));
        if (b == '\r') return QStringLiteral("\\r");
        if (b == '\n') return QStringLiteral("\\n");
        if (b == '\t') return QStringLiteral("\\t");
        return QStringLiteral("0x%1").arg(value, hexWidth, 16, QLatin1Char('0')).toUpper();
    }
    case SerialDisplayRadix::Dec:
        return QString::number(value);
    case SerialDisplayRadix::Bin:
        return QStringLiteral("%1").arg(value, qBound(5, dataBits, 9), 2, QLatin1Char('0'));
    }
    return {};
}

QString SerialDecodedFrame::statusText() const
{
    if (isBreak) return QStringLiteral("Break");
    if (parityError && framingError) return QStringLiteral("校验+帧错");
    if (parityError) return QStringLiteral("校验错");
    if (framingError) return QStringLiteral("帧错误");
    return QStringLiteral("正常");
}

int SerialDecodeResult::totalErrorFrames() const
{
    if (store)
        return int(qMin<quint64>(store->errorFrameCount(), quint64(std::numeric_limits<int>::max())));
    int count = 0;
    for (const auto &f : frames) {
        if (f.hasError()) ++count;
    }
    return count;
}

SerialDecodedFrame SerialDecodeResult::frameAt(quint64 idx) const
{
    SerialDecodedFrame out;
    if (store) {
        CompactSerialFrame cf{};
        if (store->readFrame(idx, cf)) {
            out.busId = int(cf.busId);
            out.startSample = cf.startSample;
            out.endSample = cf.endSample();
            out.startTimeMs = store->sampleToMs(cf.startSample);
            out.endTimeMs = store->sampleToMs(cf.endSample());
            out.value = cf.value;
            out.parityError = cf.parityError();
            out.framingError = cf.framingError();
            out.isBreak = cf.isBreak();
        }
        return out;
    }
    if (idx < quint64(frames.size()))
        return frames.at(int(idx));
    return out;
}

SerialDecodedPacket SerialDecodeResult::packetHeaderAt(quint64 idx) const
{
    SerialDecodedPacket out;
    if (store) {
        CompactSerialPacket cp{};
        if (store->readPacket(idx, cp)) {
            out.busId = int(cp.busId);
            out.startTimeMs = store->sampleToMs(cp.startSample);
            out.endTimeMs = store->sampleToMs(cp.endSample);
            out.firstFrameIdx = int(qMin<quint64>(cp.firstFrameIdx, quint64(std::numeric_limits<int>::max())));
            out.frameCount = int(cp.frameCount);
            out.errorCount = int(cp.errorCount);
            out.statusText = (cp.errorCount == 0)
                ? QStringLiteral("正常")
                : QStringLiteral("%1 处错误").arg(cp.errorCount);
        }
        return out;
    }
    if (idx < quint64(packets.size()))
        return packets.at(int(idx));
    return out;
}

QString SerialDecodeResult::formatPacketHex(quint64 idx, int /*dataBits*/, int maxFrames) const
{
    if (store)
        return store->formatPacketHex(idx, maxFrames);
    if (idx < quint64(packets.size()))
        return packets.at(int(idx)).hexText;
    return {};
}

QString SerialDecodeResult::formatPacketAscii(quint64 idx, int maxFrames) const
{
    if (store)
        return store->formatPacketAscii(idx, maxFrames);
    if (idx < quint64(packets.size()))
        return packets.at(int(idx)).asciiText;
    return {};
}

QString SerialDecodeResult::formatPacketModbus(quint64 idx, bool *outCrcError) const
{
    if (outCrcError) *outCrcError = false;
    QVector<quint8> bytes;
    if (store) {
        CompactSerialPacket p{};
        if (!store->readPacket(idx, p) || p.frameCount == 0)
            return {};
        const quint64 limit = std::min<quint64>(p.frameCount, 260ULL);
        bytes.reserve(int(limit));
        const quint64 totalF = store->frameCount();
        quint64 cursor = p.firstFrameIdx;
        std::vector<CompactSerialFrame> chunk(256);
        while (quint64(bytes.size()) < limit && cursor < totalF) {
            const quint64 got = store->readFrames(cursor, std::min<quint64>(256ULL, totalF - cursor), chunk.data());
            if (got == 0) break;
            bool pastEnd = false;
            for (quint64 i = 0; i < got && quint64(bytes.size()) < limit; ++i) {
                const auto &cf = chunk[size_t(i)];
                if (cf.startSample > p.endSample) { pastEnd = true; break; }
                if (cf.busId != p.busId) continue;
                bytes.append(static_cast<quint8>(cf.value & 0xFFu));
            }
            if (pastEnd) break;
            cursor += got;
        }
        return SerialDecoder::formatModbusRtuPacket(bytes, outCrcError);
    }
    if (idx >= quint64(packets.size()))
        return {};
    const auto &pkt = packets.at(int(idx));
    const int limit = qMin(pkt.frameCount, 260);
    bytes.reserve(limit);
    for (int i = pkt.firstFrameIdx; i < frames.size() && bytes.size() < limit; ++i) {
        const auto &fr = frames.at(i);
        if (fr.startTimeMs > pkt.endTimeMs + 1e-6) break;
        if (fr.busId != pkt.busId) continue;
        bytes.append(static_cast<quint8>(fr.value & 0xFFu));
    }
    return SerialDecoder::formatModbusRtuPacket(bytes, outCrcError);
}

void SerialBusStreamDecoder::begin(int busId, const SerialDecoderConfig &cfg,
                                   double sampleRate, double baseTimeMs)
{
    m_busId = busId;
    m_cfg = cfg;
    m_cfg.baudRate = qMax(300, cfg.baudRate);
    m_cfg.dataBits = qBound(5, cfg.dataBits, 9);
    m_cfg.stopBits = qBound(1.0, cfg.stopBits, 2.0);
    m_cfg.hysteresisV = qMax(0.0, cfg.hysteresisV);

    m_sampleRate = sampleRate > 0.0 ? sampleRate : 1000000.0;
    m_baseTimeMs = baseTimeMs;
    m_spb = m_sampleRate / double(m_cfg.baudRate);
    m_vHi = m_cfg.thresholdV + m_cfg.hysteresisV;
    m_vLo = m_cfg.thresholdV - m_cfg.hysteresisV;
    m_glitchMinSamples = (m_spb >= 6.0) ? qBound(3, int(std::round(0.22 * m_spb)), 8)
                                        : ((m_spb >= 4.0) ? 2 : 1);
    m_highZIdleSamples = qMax(2, int(std::round(0.35 * m_spb)));

    m_histV.clear();
    m_logicHist.clear();
    m_histStartSample = 0;
    m_totalSamplesFed = 0;

    m_rawState = m_cfg.invertLogic ? 0 : 1;
    m_deadZoneRun = 0;
    m_stableLogic = 1;
    m_pendingLogic = 1;
    m_pendingCount = 0;

    m_state = State::Idle;
    m_cursor = 1;
    m_eof = false;
    m_frames.clear();
    m_compactSink = nullptr;
    m_compactBatch.clear();
    m_emittedFrames = 0;
}

void SerialBusStreamDecoder::setCompactSink(CompactFrameSink sink)
{
    m_compactSink = std::move(sink);
    m_compactBatch.clear();
    if (m_compactSink)
        m_compactBatch.reserve(4096);
}

void SerialBusStreamDecoder::emitFrame(quint64 startSample, quint64 endSample,
                                       double startTimeMs, double endTimeMs,
                                       quint16 value, bool parityErr, bool framingErr, bool isBreak)
{
    ++m_emittedFrames;
    if (m_compactSink) {
        CompactSerialFrame cf;
        cf.startSample = startSample;
        const quint64 span = (endSample > startSample) ? (endSample - startSample) : 1ULL;
        cf.spanSamples = quint32(qMin<quint64>(span, quint64(std::numeric_limits<quint32>::max())));
        cf.value = value;
        cf.busId = quint8(m_busId & 0xFF);
        cf.flags = quint8((parityErr ? CompactSerialFrame::FlagParityErr : 0u) |
                          (framingErr ? CompactSerialFrame::FlagFramingErr : 0u) |
                          (isBreak ? CompactSerialFrame::FlagBreak : 0u));
        m_compactBatch.push_back(cf);
        if (m_compactBatch.size() >= 4096u)
            flushCompactBatch();
        return;
    }

    SerialDecodedFrame frame;
    frame.busId = m_busId;
    frame.startSample = startSample;
    frame.endSample = endSample;
    frame.startTimeMs = startTimeMs;
    frame.endTimeMs = endTimeMs;
    frame.value = value;
    frame.parityError = parityErr;
    frame.framingError = framingErr;
    frame.isBreak = isBreak;
    m_frames.append(frame);
}

void SerialBusStreamDecoder::flushCompactBatch()
{
    if (m_compactSink && !m_compactBatch.empty()) {
        m_compactSink(m_compactBatch.data(), m_compactBatch.size());
        m_compactBatch.clear();
    }
}

void SerialBusStreamDecoder::skipStrictMarkGap(quint64 nextGlobalSample)
{
    if (nextGlobalSample <= m_totalSamplesFed) return;
    // 若先前缓冲仍有未完结帧，先用若干 Mark 尾点自然结帧
    if (!m_histV.isEmpty() && m_cursor < m_totalSamplesFed) {
        const double markV = m_cfg.invertLogic ? (m_vLo - 1.0) : (m_vHi + 1.0);
        const int pad = qMax(8, m_glitchMinSamples + 4);
        std::vector<double> padBuf(size_t(pad), markV);
        const quint64 curEnd = m_totalSamplesFed;
        if (curEnd + quint64(pad) <= nextGlobalSample)
            feed(padBuf.data(), nullptr, pad, curEnd, nullptr);
    }
    const int markRawState = m_cfg.invertLogic ? 0 : 1;
    m_histV.clear();
    m_logicHist.clear();
    m_histStartSample = nextGlobalSample;
    m_totalSamplesFed = nextGlobalSample;
    m_cursor = nextGlobalSample;
    m_state = State::Idle;
    m_rawState = markRawState;
    m_stableLogic = 1;
    m_pendingLogic = 1;
    m_pendingCount = 0;
    m_deadZoneRun = 0;
}

bool SerialBusStreamDecoder::tryResolveLogic(double v, int *outLogic)
{
    if (v >= m_vHi) {
        m_rawState = 1;
        m_deadZoneRun = 0;
    } else if (v <= m_vLo) {
        m_rawState = 0;
        m_deadZoneRun = 0;
    } else {
        ++m_deadZoneRun;
        // 若此前跳变尚未达到去毛刺确认宽度即回落死区，视作窄毛刺立即回归稳定态；
        // RS-485 释放总线进入高阻死区持续超过 m_highZIdleSamples 后，恢复为空闲 Mark(1)
        const int stableRaw = m_cfg.invertLogic ? (1 - m_stableLogic) : m_stableLogic;
        if (m_rawState != stableRaw) {
            m_rawState = stableRaw;
        } else if (m_deadZoneRun >= m_highZIdleSamples) {
            m_rawState = m_cfg.invertLogic ? 0 : 1;
        }
    }
    const int logic = m_cfg.invertLogic ? (1 - m_rawState) : m_rawState;
    if (outLogic) *outLogic = logic;
    return true;
}

double SerialBusStreamDecoder::sampleAtHistory(quint64 globalIdx) const
{
    if (globalIdx < m_histStartSample) return m_histV.isEmpty() ? 0.0 : m_histV.first();
    const quint64 rel = globalIdx - m_histStartSample;
    if (rel >= quint64(m_histV.size())) return m_histV.isEmpty() ? 0.0 : m_histV.last();
    return m_histV.at(int(rel));
}

int SerialBusStreamDecoder::sampleLogicBit(quint64 targetIdx) const
{
    if (targetIdx < m_histStartSample || targetIdx >= m_totalSamplesFed) return 1;
    const auto at = [&](quint64 idx) -> int {
        return int(m_logicHist.at(int(idx - m_histStartSample)));
    };
    if (m_spb >= 7.0 && targetIdx > m_histStartSample && targetIdx + 1 < m_totalSamplesFed) {
        const int sum = at(targetIdx - 1) + at(targetIdx) + at(targetIdx + 1);
        return sum >= 2 ? 1 : 0;
    }
    return at(targetIdx);
}

void SerialBusStreamDecoder::trimHistory(quint64 keepFromGlobal)
{
    if (keepFromGlobal <= m_histStartSample) return;
    const quint64 drop = keepFromGlobal - m_histStartSample;
    if (drop < 16384ULL) return;
    const int count = int(qMin<quint64>(drop, quint64(m_histV.size())));
    m_histV.remove(0, count);
    m_logicHist.remove(0, count);
    m_histStartSample += quint64(count);
}

void SerialBusStreamDecoder::feed(const double *pos, const double *neg, int count, quint64 firstGlobalSample,
                                  const std::atomic_bool *cancel)
{
    if (!pos || count <= 0) return;
    if (m_totalSamplesFed == 0) {
        m_histStartSample = firstGlobalSample;
        m_totalSamplesFed = firstGlobalSample;
        m_cursor = firstGlobalSample + 1;
    }

    m_histV.reserve(m_histV.size() + count);
    m_logicHist.reserve(m_logicHist.size() + count);

    for (int i = 0; i < count; ++i) {
        if ((i & 0xFFFF) == 0 && cancel && cancel->load(std::memory_order_relaxed))
            return;
        const double v = neg ? (pos[i] - neg[i]) : pos[i];
        m_histV.append(v);

        int rawLogic = 1;
        tryResolveLogic(v, &rawLogic);

        if (m_glitchMinSamples <= 1) {
            m_stableLogic = rawLogic;
            m_logicHist.append(quint8(rawLogic));
        } else {
            if (rawLogic == m_stableLogic) {
                m_pendingLogic = m_stableLogic;
                m_pendingCount = 0;
                m_logicHist.append(quint8(m_stableLogic));
            } else {
                if (rawLogic != m_pendingLogic) {
                    m_pendingLogic = rawLogic;
                    m_pendingCount = 1;
                } else {
                    ++m_pendingCount;
                }
                if (m_pendingCount >= m_glitchMinSamples) {
                    m_stableLogic = rawLogic;
                    m_logicHist.append(quint8(m_stableLogic));
                    // 回填同跳变脉冲的前 pendingCount-1 点（此时仍在解码游标之后）
                    const int back = qMin(m_pendingCount - 1, m_logicHist.size() - 1);
                    const int first = m_logicHist.size() - 1 - back;
                    for (int k = first; k < m_logicHist.size() - 1; ++k) {
                        if (quint64(k) + m_histStartSample >= m_cursor)
                            m_logicHist[k] = quint8(m_stableLogic);
                    }
                    m_pendingCount = 0;
                } else {
                    m_logicHist.append(quint8(m_stableLogic));
                }
            }
        }
    }
    m_totalSamplesFed += quint64(count);
    processLoop();
}

void SerialBusStreamDecoder::feedRawI16(const qint16 *src, int count, quint64 firstGlobalSample,
                                        double scale, double offset,
                                        const std::atomic_bool *cancel)
{
    if (!src || count <= 0) return;
    if (m_totalSamplesFed == 0) {
        m_histStartSample = firstGlobalSample;
        m_totalSamplesFed = firstGlobalSample;
        m_cursor = firstGlobalSample + 1;
    }

    // 计算与 double(s)*scale + offset >= vHi / <= vLo 100% 比特精确等价的 int16 阈值
    auto computeExactRawThresholds = [&](bool &markIsGe, int &markThr, int &spaceThr) -> bool {
        if (scale == 0.0 || !std::isfinite(scale) || !std::isfinite(offset))
            return false;
        if (scale > 0.0) {
            auto rawGe = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d <= -32768.0) return -32768;
                if (d > 32767.0) return 32768;
                int c = int(std::ceil(d));
                while (c > -32768 && double(c - 1) * scale + offset >= vThr) --c;
                while (c <= 32767 && double(c) * scale + offset < vThr) ++c;
                return c;
            };
            auto rawLe = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d >= 32767.0) return 32767;
                if (d < -32768.0) return -32769;
                int c = int(std::floor(d));
                while (c < 32767 && double(c + 1) * scale + offset <= vThr) ++c;
                while (c >= -32768 && double(c) * scale + offset > vThr) --c;
                return c;
            };
            const int hiC = rawGe(m_vHi); // rawState = 1
            const int loC = rawLe(m_vLo); // rawState = 0
            if (!m_cfg.invertLogic) {
                markIsGe = true;
                markThr = hiC;
                spaceThr = loC;
            } else {
                markIsGe = false;
                markThr = loC;
                spaceThr = hiC;
            }
        } else {
            // scale < 0: 较大的原始码对应较低电压
            auto rawLeForGeV = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d >= 32767.0) return 32767;
                if (d < -32768.0) return -32769;
                int c = int(std::floor(d));
                while (c < 32767 && double(c + 1) * scale + offset >= vThr) ++c;
                while (c >= -32768 && double(c) * scale + offset < vThr) --c;
                return c;
            };
            auto rawGeForLeV = [&](double vThr) -> int {
                const double d = (vThr - offset) / scale;
                if (d <= -32768.0) return -32768;
                if (d > 32767.0) return 32768;
                int c = int(std::ceil(d));
                while (c > -32768 && double(c - 1) * scale + offset <= vThr) --c;
                while (c <= 32767 && double(c) * scale + offset > vThr) ++c;
                return c;
            };
            const int hiC = rawLeForGeV(m_vHi); // rawState = 1 (s <= hiC)
            const int loC = rawGeForLeV(m_vLo); // rawState = 0 (s >= loC)
            if (!m_cfg.invertLogic) {
                markIsGe = false;
                markThr = hiC;
                spaceThr = loC;
            } else {
                markIsGe = true;
                markThr = loC;
                spaceThr = hiC;
            }
        }
        return true;
    };

    bool markIsGe = true;
    int markThr = 0;
    int spaceThr = 0;
    const bool thresholdsOk = (m_spb >= 1.5) && computeExactRawThresholds(markIsGe, markThr, spaceThr);

    auto feedSlowRange = [&](int from, int to) {
        if (from >= to) return;
        const int n = to - from;
        m_histV.reserve(m_histV.size() + n);
        m_logicHist.reserve(m_logicHist.size() + n);
        for (int i = from; i < to; ++i) {
            const double v = double(src[i]) * scale + offset;
            m_histV.append(v);
            int rawLogic = 1;
            tryResolveLogic(v, &rawLogic);
            if (m_glitchMinSamples <= 1) {
                m_stableLogic = rawLogic;
                m_logicHist.append(quint8(rawLogic));
            } else if (rawLogic == m_stableLogic) {
                m_pendingLogic = m_stableLogic;
                m_pendingCount = 0;
                m_logicHist.append(quint8(m_stableLogic));
            } else {
                if (rawLogic != m_pendingLogic) {
                    m_pendingLogic = rawLogic;
                    m_pendingCount = 1;
                } else {
                    ++m_pendingCount;
                }
                if (m_pendingCount >= m_glitchMinSamples) {
                    m_stableLogic = rawLogic;
                    m_logicHist.append(quint8(m_stableLogic));
                    const int back = qMin(m_pendingCount - 1, m_logicHist.size() - 1);
                    const int first = m_logicHist.size() - 1 - back;
                    for (int k = first; k < m_logicHist.size() - 1; ++k) {
                        if (quint64(k) + m_histStartSample >= m_cursor)
                            m_logicHist[k] = quint8(m_stableLogic);
                    }
                    m_pendingCount = 0;
                } else {
                    m_logicHist.append(quint8(m_stableLogic));
                }
            }
        }
        m_totalSamplesFed += quint64(n);
        processLoop();
    };

    if (!thresholdsOk) {
        feedSlowRange(0, count);
        return;
    }

    auto classify = [&](qint16 s) -> int {
        if (markIsGe)
            return (int(s) >= markThr) ? 1 : ((int(s) <= spaceThr) ? 0 : -1);
        return (int(s) <= markThr) ? 1 : ((int(s) >= spaceThr) ? 0 : -1);
    };

    const int g = m_glitchMinSamples;
    const int hasParity = (m_cfg.parity != SerialParity::None) ? 1 : 0;
    const double frameBits = 1.0 + m_cfg.dataBits + hasParity + m_cfg.stopBits;
    const int maxFrameSamples = int(std::ceil((frameBits + 2.0) * m_spb)) + g + 8;
    const bool useMaj3 = (m_spb >= 7.0);
    const int markRawState = m_cfg.invertLogic ? 0 : 1;
    const double invRateMs = 1000.0 / m_sampleRate;

    // 确认在 targetIdx 处的滤波后逻辑位：若局部窗口全为严格 Mark 或全为严格 Space，则数学上 100% 等价
    auto fastSampleBit = [&](int targetIdx, int &outBit) -> bool {
        const int loCheck = targetIdx - g;
        const int hiCheck = useMaj3 ? (targetIdx + 1) : targetIdx;
        if (loCheck < 0 || hiCheck >= count) return false;
        const int c0 = classify(src[loCheck]);
        if (c0 < 0) return false;
        for (int k = loCheck + 1; k <= hiCheck; ++k) {
            if (classify(src[k]) != c0) return false;
        }
        outBit = c0;
        return true;
    };

    auto allMarkWindow = [&](int from, int toIncl) -> bool {
        if (from < 0 || toIncl >= count) return false;
        for (int k = from; k <= toIncl; ++k) {
            if (classify(src[k]) != 1) return false;
        }
        return true;
    };

    auto allSpaceWindow = [&](int from, int toIncl) -> bool {
        if (from < 0 || toIncl >= count) return false;
        for (int k = from; k <= toIncl; ++k) {
            if (classify(src[k]) != 0) return false;
        }
        return true;
    };

    int pos = 0;

    // 若上一个跨块帧仍挂起，先用慢路径消化头部直到追平
    if (m_totalSamplesFed > firstGlobalSample || m_cursor < m_totalSamplesFed ||
        m_state != State::Idle || m_stableLogic != 1 || m_deadZoneRun != 0 || m_pendingCount != 0) {
        const int headEnd = qMin(count, maxFrameSamples + 32);
        feedSlowRange(0, headEnd);
        pos = headEnd;
    }

    while (pos < count) {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return;
        // 检查是否处于干净的 Idle-Mark 态且历史已追平
        const bool cleanIdle = (m_state == State::Idle &&
                                m_stableLogic == 1 &&
                                m_rawState == markRawState &&
                                m_deadZoneRun == 0 &&
                                m_pendingCount == 0 &&
                                m_cursor + quint64(g + 2) >= m_totalSamplesFed);
        if (!cleanIdle) {
            // 同步至当前 pos，用慢路径推进一个有限窗口，尝试恢复干净态
            const int stepEnd = qMin(count, pos + qMax(64, maxFrameSamples));
            feedSlowRange(pos, stepEnd);
            pos = stepEnd;
            continue;
        }

        // 若尚未有历史或至少保留前 1 个 Mark 样点供边界插值
        if (pos == 0 && m_histV.isEmpty()) {
            const int initTake = qMin(count, g + 2);
            feedSlowRange(0, initTake);
            pos = initTake;
            continue;
        }

        // 确保 m_histV/m_logicHist 清空并同步游标到 firstGlobalSample + pos（前面均是严格 Mark）
        const quint64 gPos = firstGlobalSample + quint64(pos);
        // 1) AVX2 高速跳过连续空闲 Mark=1 样点（16 样点/周期）
        int nextIdx = pos;
        if (markIsGe) {
            if (markThr >= -32768 && markThr <= 32767)
                nextIdx = ScopeSimd::findFirstBelowI16(src, pos, count, qint16(markThr));
            else if (markThr <= -32768)
                nextIdx = count;
        } else {
            if (markThr >= -32768 && markThr <= 32767)
                nextIdx = ScopeSimd::findFirstAboveI16(src, pos, count, qint16(markThr));
            else if (markThr >= 32767)
                nextIdx = count;
        }

        if (nextIdx >= count) {
            // 整个剩余块全是空闲 Mark=1：保留末尾最多 g+2 个点给下一跨块，零分配直接跳过！
            const int tailKeep = qMin(count - pos, g + 2);
            const int skipEnd = count - tailKeep;
            if (skipEnd > pos) {
                m_histV.clear();
                m_logicHist.clear();
                m_histStartSample = firstGlobalSample + quint64(skipEnd);
                m_totalSamplesFed = m_histStartSample;
                m_cursor = m_histStartSample;
            }
            feedSlowRange(skipEnd, count);
            return;
        }

        // 跳过 [pos .. nextIdx - 1] 的空闲 Mark 区间
        if (nextIdx > pos) {
            // 如果跳过了至少 1 个 Mark，则 nextIdx - 1 保证是 Mark
            m_histV.clear();
            m_logicHist.clear();
            m_histStartSample = firstGlobalSample + quint64(nextIdx);
            m_totalSamplesFed = m_histStartSample;
            m_cursor = m_histStartSample;
            pos = nextIdx;
        } else if (gPos > m_totalSamplesFed) {
            m_histV.clear();
            m_logicHist.clear();
            m_histStartSample = gPos;
            m_totalSamplesFed = gPos;
            m_cursor = gPos;
        }

        // 2) 尝试整帧直解快路径（支持瞬变沿以及 1..deadTol 点单调 RC 缓沿跨越死区）
        const int safeCount = count - (g + 1);
        bool fastFrameDone = false;
        const int maxRcDead = qBound(0, int(m_spb * 0.25), qMax(2, g));
        int spaceStart = pos;
        if (pos >= 1 && classify(src[pos - 1]) == 1) {
            int dz = 0;
            while (spaceStart < safeCount && dz < maxRcDead && classify(src[spaceStart]) < 0) {
                ++spaceStart;
                ++dz;
            }
        }
        if (pos >= 1 && spaceStart + maxFrameSamples < safeCount &&
            classify(src[pos - 1]) == 1 && allSpaceWindow(spaceStart, spaceStart + g - 1)) {
            const double vPrev = double(src[spaceStart - 1]) * scale + offset;
            const double vCur = double(src[spaceStart]) * scale + offset;
            double frac = 0.5;
            const double dv = vCur - vPrev;
            const bool expectedDir = m_cfg.invertLogic ? (dv > 1e-9) : (dv < -1e-9);
            if (expectedDir && std::abs(dv) > 1e-12)
                frac = qBound(0.0, (m_cfg.thresholdV - vPrev) / dv, 1.0);
            const double startExactLocal = double(spaceStart - 1) + frac;
            const double startExactGlobal = double(firstGlobalSample) + startExactLocal;

            const double stopPosLocal = startExactLocal + (1.5 + m_cfg.dataBits + hasParity) * m_spb;
            const int stopMidLocal = int(qRound64(stopPosLocal));
            const int neededEndLocal = useMaj3 ? (stopMidLocal + 2) : (stopMidLocal + 1);

            if (neededEndLocal < safeCount) {
                int startMidBit = 1;
                const int startMidLocal = qMax(0, int(qRound64(startExactLocal + 0.5 * m_spb)));
                bool ok = fastSampleBit(startMidLocal, startMidBit);
                if (ok && startMidBit == 0) {
                    quint16 value = 0;
                    int onesCount = 0;
                    for (int bitIdx = 0; bitIdx < m_cfg.dataBits && ok; ++bitIdx) {
                        const int bIdx = int(qRound64(startExactLocal + (1.5 + bitIdx) * m_spb));
                        int bit = 0;
                        ok = fastSampleBit(bIdx, bit);
                        onesCount += bit;
                        if (m_cfg.bitOrder == SerialBitOrder::LsbFirst)
                            value |= static_cast<quint16>(bit << bitIdx);
                        else
                            value = static_cast<quint16>((value << 1) | bit);
                    }
                    bool parityErr = false;
                    if (ok && hasParity) {
                        const int pIdx = int(qRound64(startExactLocal + (1.5 + m_cfg.dataBits) * m_spb));
                        int pBit = 0;
                        ok = fastSampleBit(pIdx, pBit);
                        switch (m_cfg.parity) {
                        case SerialParity::Even:  parityErr = (((onesCount + pBit) & 1) != 0); break;
                        case SerialParity::Odd:   parityErr = (((onesCount + pBit) & 1) == 0); break;
                        case SerialParity::Mark:  parityErr = (pBit != 1); break;
                        case SerialParity::Space: parityErr = (pBit != 0); break;
                        case SerialParity::None:  break;
                        }
                    }
                    int stopBit = 0;
                    if (ok)
                        ok = fastSampleBit(stopMidLocal, stopBit);

                    if (ok) {
                        const bool framingErr = (stopBit != 1);
                        const bool isBreak = framingErr && (value == 0) && (!hasParity || !parityErr);

                        const quint64 startSmp = firstGlobalSample + quint64(spaceStart - 1);
                        const quint64 endSmp = qMax(startSmp + 1, quint64(qRound64(startExactGlobal + frameBits * m_spb)));
                        emitFrame(startSmp, endSmp,
                                  m_baseTimeMs + startExactGlobal * invRateMs,
                                  m_baseTimeMs + (startExactGlobal + frameBits * m_spb) * invRateMs,
                                  value, parityErr && !isBreak, framingErr && !isBreak, isBreak);

                        if (!framingErr) {
                            const int nextAdvLocal = qMax(spaceStart + 1, int(qRound64(
                                startExactLocal + (1.0 + m_cfg.dataBits + hasParity + 0.35 * m_cfg.stopBits) * m_spb)));
                            // fastSampleBit(stopMidLocal) 已验证 [stopMidLocal - g .. stopMidLocal] 全为严格 Mark；
                            // 仅需检查该范围外与 nextAdvLocal - 1 之间的剩余区间即可保证 100% 比特等价！
                            const bool stopClean = (nextAdvLocal < count) &&
                                ((nextAdvLocal - 1 >= stopMidLocal - g) || allMarkWindow(nextAdvLocal - 1, stopMidLocal - g - 1)) &&
                                ((nextAdvLocal - 1 <= stopMidLocal) || allMarkWindow(stopMidLocal + 1, nextAdvLocal - 1));
                            if (stopClean) {
                                // Stop 位干净：零分配直接跳至 nextAdvLocal 立刻恢复 AVX2 扫下一帧！
                                pos = nextAdvLocal;
                                m_histV.clear();
                                m_logicHist.clear();
                                m_histStartSample = firstGlobalSample + quint64(pos);
                                m_totalSamplesFed = m_histStartSample;
                                m_cursor = m_histStartSample;
                                m_state = State::Idle;
                                m_rawState = markRawState;
                                m_stableLogic = 1;
                                m_pendingLogic = 1;
                                m_pendingCount = 0;
                                m_deadZoneRun = 0;
                                fastFrameDone = true;
                            } else {
                                // Stop 位末端临近噪声或下一帧：将 [stopMidLocal .. min(count, nextAdvLocal + g + 8)] 交回慢路径精确衔接
                                const int resumeFrom = qMax(0, stopMidLocal - g);
                                m_histV.clear();
                                m_logicHist.clear();
                                m_histStartSample = firstGlobalSample + quint64(resumeFrom);
                                m_totalSamplesFed = m_histStartSample;
                                m_cursor = firstGlobalSample + quint64(nextAdvLocal);
                                m_state = State::Idle;
                                m_rawState = markRawState;
                                m_stableLogic = 1;
                                m_pendingLogic = 1;
                                m_pendingCount = 0;
                                m_deadZoneRun = 0;
                                const int slowTo = qMin(count, nextAdvLocal + maxFrameSamples);
                                feedSlowRange(resumeFrom, slowTo);
                                pos = slowTo;
                                fastFrameDone = true;
                            }
                        } else {
                            // 帧错误：进入 ResyncHigh，用 AVX2 跳过连续 Space 直到恢复高电平
                            int resyncPos = qMin(count, stopMidLocal + 1);
                            m_state = State::ResyncHigh;
                            m_rawState = 1 - markRawState;
                            m_stableLogic = 0;
                            m_pendingLogic = 0;
                            m_pendingCount = 0;
                            m_deadZoneRun = 0;
                            if (resyncPos < count) {
                                int nonSpace = resyncPos;
                                if (markIsGe) {
                                    if (spaceThr >= -32768 && spaceThr <= 32767)
                                        nonSpace = ScopeSimd::findFirstAboveI16(src, resyncPos, count, qint16(spaceThr));
                                } else {
                                    if (spaceThr >= -32768 && spaceThr <= 32767)
                                        nonSpace = ScopeSimd::findFirstBelowI16(src, resyncPos, count, qint16(spaceThr));
                                }
                                resyncPos = qMax(resyncPos, nonSpace - 1);
                            }
                            m_histV.clear();
                            m_logicHist.clear();
                            m_histStartSample = firstGlobalSample + quint64(resyncPos);
                            m_totalSamplesFed = m_histStartSample;
                            m_cursor = m_histStartSample;
                            const int slowTo = qMin(count, resyncPos + maxFrameSamples);
                            feedSlowRange(resyncPos, slowTo);
                            pos = slowTo;
                            fastFrameDone = true;
                        }
                    }
                }
            }
        }

        if (!fastFrameDone) {
            // 含噪声/毛刺/死区/临近块尾：把从 pos-1 起的一段送入 100% 精确慢路径
            const int seedFrom = qMax(0, pos - 1);
            if (m_histV.isEmpty()) {
                m_histStartSample = firstGlobalSample + quint64(seedFrom);
                m_totalSamplesFed = m_histStartSample;
                m_cursor = firstGlobalSample + quint64(qMax(1, pos));
                feedSlowRange(seedFrom, pos);
            }
            const int slowTo = qMin(count, pos + maxFrameSamples);
            feedSlowRange(pos, slowTo);
            pos = slowTo;
        }
    }
}

void SerialBusStreamDecoder::feedDiffRawI16(const qint16 *srcA, double scaleA, double offsetA,
                                            const qint16 *srcB, double scaleB, double offsetB,
                                            int count, quint64 firstGlobalSample,
                                            const std::atomic_bool *cancel)
{
    if (!srcA || !srcB || count <= 0) return;
    if (m_totalSamplesFed == 0) {
        m_histStartSample = firstGlobalSample;
        m_totalSamplesFed = firstGlobalSample;
        m_cursor = firstGlobalSample + 1;
    }

    const double netOff = offsetA - offsetB;
    const auto sampleV = [&](int i) -> double {
        return double(srcA[i]) * scaleA - double(srcB[i]) * scaleB + netOff;
    };

    auto feedSlowRange = [&](int from, int to) {
        if (from >= to) return;
        const int n = to - from;
        m_histV.reserve(m_histV.size() + n);
        m_logicHist.reserve(m_logicHist.size() + n);
        for (int i = from; i < to; ++i) {
            if ((i & 0xFFFF) == 0 && cancel && cancel->load(std::memory_order_relaxed))
                return;
            const double v = sampleV(i);
            m_histV.append(v);
            int rawLogic = 1;
            tryResolveLogic(v, &rawLogic);
            if (m_glitchMinSamples <= 1) {
                m_stableLogic = rawLogic;
                m_logicHist.append(quint8(rawLogic));
            } else if (rawLogic == m_stableLogic) {
                m_pendingLogic = m_stableLogic;
                m_pendingCount = 0;
                m_logicHist.append(quint8(m_stableLogic));
            } else {
                if (rawLogic != m_pendingLogic) {
                    m_pendingLogic = rawLogic;
                    m_pendingCount = 1;
                } else {
                    ++m_pendingCount;
                }
                if (m_pendingCount >= m_glitchMinSamples) {
                    m_stableLogic = rawLogic;
                    m_logicHist.append(quint8(m_stableLogic));
                    const int back = qMin(m_pendingCount - 1, m_logicHist.size() - 1);
                    const int first = m_logicHist.size() - 1 - back;
                    for (int k = first; k < m_logicHist.size() - 1; ++k) {
                        if (quint64(k) + m_histStartSample >= m_cursor)
                            m_logicHist[k] = quint8(m_stableLogic);
                    }
                    m_pendingCount = 0;
                } else {
                    m_logicHist.append(quint8(m_stableLogic));
                }
            }
        }
        m_totalSamplesFed += quint64(n);
        processLoop();
    };

    if (m_spb < 1.5 || !std::isfinite(scaleA) || !std::isfinite(scaleB) || !std::isfinite(netOff)) {
        feedSlowRange(0, count);
        return;
    }

    // 检查是否同比例尺（绝大多数 485/422 双通道量程一致 -> 纯 int32 差值 SIMD 跳扫，零浮点！）
    const bool equalScale = (scaleA != 0.0) &&
                            (std::fabs(scaleA - scaleB) <= 1e-12 * std::fabs(scaleA));
    bool markIsGeI32 = true;
    qint32 markDiffThr = 0;
    qint32 spaceDiffThr = 0;
    if (equalScale) {
        if (scaleA > 0.0) {
            auto diffGe = [&](double vThr) -> qint32 {
                const double d = (vThr - netOff) / scaleA;
                if (d <= -65536.0) return -65536;
                if (d > 65536.0) return 65537;
                qint32 c = qint32(std::ceil(d));
                while (c > -65536 && double(c - 1) * scaleA + netOff >= vThr) --c;
                while (c <= 65536 && double(c) * scaleA + netOff < vThr) ++c;
                return c;
            };
            auto diffLe = [&](double vThr) -> qint32 {
                const double d = (vThr - netOff) / scaleA;
                if (d >= 65536.0) return 65536;
                if (d < -65536.0) return -65537;
                qint32 c = qint32(std::floor(d));
                while (c < 65536 && double(c + 1) * scaleA + netOff <= vThr) ++c;
                while (c >= -65536 && double(c) * scaleA + netOff > vThr) --c;
                return c;
            };
            const qint32 hiC = diffGe(m_vHi);
            const qint32 loC = diffLe(m_vLo);
            if (!m_cfg.invertLogic) { markIsGeI32 = true; markDiffThr = hiC; spaceDiffThr = loC; }
            else                    { markIsGeI32 = false; markDiffThr = loC; spaceDiffThr = hiC; }
        } else {
            auto diffLeGe = [&](double vThr) -> qint32 {
                const double d = (vThr - netOff) / scaleA;
                if (d >= 65536.0) return 65536;
                if (d < -65536.0) return -65537;
                qint32 c = qint32(std::floor(d));
                while (c < 65536 && double(c + 1) * scaleA + netOff >= vThr) ++c;
                while (c >= -65536 && double(c) * scaleA + netOff < vThr) --c;
                return c;
            };
            auto diffGeLe = [&](double vThr) -> qint32 {
                const double d = (vThr - netOff) / scaleA;
                if (d <= -65536.0) return -65536;
                if (d > 65536.0) return 65537;
                qint32 c = qint32(std::ceil(d));
                while (c > -65536 && double(c - 1) * scaleA + netOff <= vThr) --c;
                while (c <= 65536 && double(c) * scaleA + netOff > vThr) ++c;
                return c;
            };
            const qint32 hiC = diffLeGe(m_vHi);
            const qint32 loC = diffGeLe(m_vLo);
            if (!m_cfg.invertLogic) { markIsGeI32 = false; markDiffThr = hiC; spaceDiffThr = loC; }
            else                    { markIsGeI32 = true; markDiffThr = loC; spaceDiffThr = hiC; }
        }
    }

    auto classifyIdx = [&](int idx) -> int {
        if (equalScale) {
            const qint32 d = qint32(srcA[idx]) - qint32(srcB[idx]);
            if (markIsGeI32)
                return (d >= markDiffThr) ? 1 : ((d <= spaceDiffThr) ? 0 : -1);
            return (d <= markDiffThr) ? 1 : ((d >= spaceDiffThr) ? 0 : -1);
        }
        const double v = sampleV(idx);
        if (!m_cfg.invertLogic)
            return (v >= m_vHi) ? 1 : ((v <= m_vLo) ? 0 : -1);
        return (v <= m_vLo) ? 1 : ((v >= m_vHi) ? 0 : -1);
    };

    const int g = m_glitchMinSamples;
    const int hasParity = (m_cfg.parity != SerialParity::None) ? 1 : 0;
    const double frameBits = 1.0 + m_cfg.dataBits + hasParity + m_cfg.stopBits;
    const int maxFrameSamples = int(std::ceil((frameBits + 2.0) * m_spb)) + g + 8;
    const bool useMaj3 = (m_spb >= 7.0);
    const int markRawState = m_cfg.invertLogic ? 0 : 1;
    const double invRateMs = 1000.0 / m_sampleRate;

    auto fastSampleBit = [&](int targetIdx, int &outBit) -> bool {
        const int loCheck = targetIdx - g;
        const int hiCheck = useMaj3 ? (targetIdx + 1) : targetIdx;
        if (loCheck < 0 || hiCheck >= count) return false;
        const int c0 = classifyIdx(loCheck);
        if (c0 < 0) return false;
        for (int k = loCheck + 1; k <= hiCheck; ++k) {
            if (classifyIdx(k) != c0) return false;
        }
        outBit = c0;
        return true;
    };

    auto allClassWindow = [&](int from, int toIncl, int cls) -> bool {
        if (from < 0 || toIncl >= count) return false;
        for (int k = from; k <= toIncl; ++k) {
            if (classifyIdx(k) != cls) return false;
        }
        return true;
    };

    int pos = 0;
    if (m_totalSamplesFed > firstGlobalSample || m_cursor < m_totalSamplesFed ||
        m_state != State::Idle || m_stableLogic != 1 || m_deadZoneRun != 0 || m_pendingCount != 0) {
        const int headEnd = qMin(count, maxFrameSamples + 32);
        feedSlowRange(0, headEnd);
        pos = headEnd;
    }

    while (pos < count) {
        if (cancel && cancel->load(std::memory_order_relaxed))
            return;

        const bool cleanIdle = (m_state == State::Idle &&
                                m_stableLogic == 1 &&
                                m_rawState == markRawState &&
                                m_deadZoneRun == 0 &&
                                m_pendingCount == 0 &&
                                m_cursor + quint64(g + 2) >= m_totalSamplesFed);
        if (!cleanIdle) {
            const int stepEnd = qMin(count, pos + qMax(64, maxFrameSamples));
            feedSlowRange(pos, stepEnd);
            pos = stepEnd;
            continue;
        }

        if (pos == 0 && m_histV.isEmpty()) {
            const int initTake = qMin(count, g + 2);
            feedSlowRange(0, initTake);
            pos = initTake;
            continue;
        }

        // 1) SIMD 差分空闲跳扫（16 样点/周期 AVX2 或 8 样点/周期 SSE2）
        int nextIdx = pos;
        if (equalScale) {
            nextIdx = ScopeSimd::findFirstDiffViolI16(srcA, srcB, pos, count, markIsGeI32, markDiffThr);
        } else {
            nextIdx = ScopeSimd::findFirstScaledDiffViolI16(
                srcA, srcB, pos, count, scaleA, scaleB, netOff,
                !m_cfg.invertLogic, !m_cfg.invertLogic ? m_vHi : m_vLo);
        }

        if (nextIdx >= count) {
            const int tailKeep = qMin(count - pos, g + 2);
            const int skipEnd = count - tailKeep;
            if (skipEnd > pos) {
                m_histV.clear();
                m_logicHist.clear();
                m_histStartSample = firstGlobalSample + quint64(skipEnd);
                m_totalSamplesFed = m_histStartSample;
                m_cursor = m_histStartSample;
            }
            feedSlowRange(skipEnd, count);
            return;
        }

        if (nextIdx > pos) {
            m_histV.clear();
            m_logicHist.clear();
            m_histStartSample = firstGlobalSample + quint64(nextIdx);
            m_totalSamplesFed = m_histStartSample;
            m_cursor = m_histStartSample;
            pos = nextIdx;
        } else if (firstGlobalSample + quint64(pos) > m_totalSamplesFed) {
            m_histV.clear();
            m_logicHist.clear();
            m_histStartSample = firstGlobalSample + quint64(pos);
            m_totalSamplesFed = m_histStartSample;
            m_cursor = m_histStartSample;
        }

        // 2) 零分配差分整帧直解快路径（含 RC 缓沿跨越死区容忍）
        const int safeCount = count - (g + 1);
        bool fastFrameDone = false;
        const int maxRcDead = qBound(0, int(m_spb * 0.25), qMax(2, g));
        int spaceStart = pos;
        if (pos >= 1 && classifyIdx(pos - 1) == 1) {
            int dz = 0;
            while (spaceStart < safeCount && dz < maxRcDead && classifyIdx(spaceStart) < 0) {
                ++spaceStart;
                ++dz;
            }
        }
        if (pos >= 1 && spaceStart + maxFrameSamples < safeCount &&
            classifyIdx(pos - 1) == 1 && allClassWindow(spaceStart, spaceStart + g - 1, 0)) {
            const double vPrev = sampleV(spaceStart - 1);
            const double vCur = sampleV(spaceStart);
            double frac = 0.5;
            const double dv = vCur - vPrev;
            const bool expectedDir = m_cfg.invertLogic ? (dv > 1e-9) : (dv < -1e-9);
            if (expectedDir && std::abs(dv) > 1e-12)
                frac = qBound(0.0, (m_cfg.thresholdV - vPrev) / dv, 1.0);
            const double startExactLocal = double(spaceStart - 1) + frac;
            const double startExactGlobal = double(firstGlobalSample) + startExactLocal;

            const double stopPosLocal = startExactLocal + (1.5 + m_cfg.dataBits + hasParity) * m_spb;
            const int stopMidLocal = int(qRound64(stopPosLocal));
            const int neededEndLocal = useMaj3 ? (stopMidLocal + 2) : (stopMidLocal + 1);

            if (neededEndLocal < safeCount) {
                int startMidBit = 1;
                const int startMidLocal = qMax(0, int(qRound64(startExactLocal + 0.5 * m_spb)));
                bool ok = fastSampleBit(startMidLocal, startMidBit);
                if (ok && startMidBit == 0) {
                    quint16 value = 0;
                    int onesCount = 0;
                    for (int bitIdx = 0; bitIdx < m_cfg.dataBits && ok; ++bitIdx) {
                        const int bIdx = int(qRound64(startExactLocal + (1.5 + bitIdx) * m_spb));
                        int bit = 0;
                        ok = fastSampleBit(bIdx, bit);
                        onesCount += bit;
                        if (m_cfg.bitOrder == SerialBitOrder::LsbFirst)
                            value |= static_cast<quint16>(bit << bitIdx);
                        else
                            value = static_cast<quint16>((value << 1) | bit);
                    }
                    bool parityErr = false;
                    if (ok && hasParity) {
                        const int pIdx = int(qRound64(startExactLocal + (1.5 + m_cfg.dataBits) * m_spb));
                        int pBit = 0;
                        ok = fastSampleBit(pIdx, pBit);
                        switch (m_cfg.parity) {
                        case SerialParity::Even:  parityErr = (((onesCount + pBit) & 1) != 0); break;
                        case SerialParity::Odd:   parityErr = (((onesCount + pBit) & 1) == 0); break;
                        case SerialParity::Mark:  parityErr = (pBit != 1); break;
                        case SerialParity::Space: parityErr = (pBit != 0); break;
                        case SerialParity::None:  break;
                        }
                    }
                    int stopBit = 0;
                    if (ok) ok = fastSampleBit(stopMidLocal, stopBit);

                    if (ok) {
                        const bool framingErr = (stopBit != 1);
                        const bool isBreak = framingErr && (value == 0) && (!hasParity || !parityErr);
                        const quint64 startSmp = firstGlobalSample + quint64(spaceStart - 1);
                        const quint64 endSmp = qMax(startSmp + 1, quint64(qRound64(startExactGlobal + frameBits * m_spb)));
                        emitFrame(startSmp, endSmp,
                                  m_baseTimeMs + startExactGlobal * invRateMs,
                                  m_baseTimeMs + (startExactGlobal + frameBits * m_spb) * invRateMs,
                                  value, parityErr && !isBreak, framingErr && !isBreak, isBreak);

                        if (!framingErr) {
                            const int nextAdvLocal = qMax(spaceStart + 1, int(qRound64(
                                startExactLocal + (1.0 + m_cfg.dataBits + hasParity + 0.35 * m_cfg.stopBits) * m_spb)));
                            const bool stopClean = (nextAdvLocal < count) &&
                                ((nextAdvLocal - 1 >= stopMidLocal - g) || allClassWindow(nextAdvLocal - 1, stopMidLocal - g - 1, 1)) &&
                                ((nextAdvLocal - 1 <= stopMidLocal) || allClassWindow(stopMidLocal + 1, nextAdvLocal - 1, 1));
                            if (stopClean) {
                                pos = nextAdvLocal;
                                m_histV.clear();
                                m_logicHist.clear();
                                m_histStartSample = firstGlobalSample + quint64(pos);
                                m_totalSamplesFed = m_histStartSample;
                                m_cursor = m_histStartSample;
                                m_state = State::Idle;
                                m_rawState = markRawState;
                                m_stableLogic = 1;
                                m_pendingLogic = 1;
                                m_pendingCount = 0;
                                m_deadZoneRun = 0;
                                fastFrameDone = true;
                            } else {
                                const int resumeFrom = qMax(0, stopMidLocal - g);
                                m_histV.clear();
                                m_logicHist.clear();
                                m_histStartSample = firstGlobalSample + quint64(resumeFrom);
                                m_totalSamplesFed = m_histStartSample;
                                m_cursor = firstGlobalSample + quint64(nextAdvLocal);
                                m_state = State::Idle;
                                m_rawState = markRawState;
                                m_stableLogic = 1;
                                m_pendingLogic = 1;
                                m_pendingCount = 0;
                                m_deadZoneRun = 0;
                                const int slowTo = qMin(count, nextAdvLocal + maxFrameSamples);
                                feedSlowRange(resumeFrom, slowTo);
                                pos = slowTo;
                                fastFrameDone = true;
                            }
                        } else {
                            int resyncPos = qMin(count, stopMidLocal + 1);
                            m_state = State::ResyncHigh;
                            m_rawState = 1 - markRawState;
                            m_stableLogic = 0;
                            m_pendingLogic = 0;
                            m_pendingCount = 0;
                            m_deadZoneRun = 0;
                            if (resyncPos < count) {
                                int nonSpace = resyncPos;
                                if (equalScale) {
                                    nonSpace = ScopeSimd::findFirstDiffViolI16(
                                        srcA, srcB, resyncPos, count, !markIsGeI32, spaceDiffThr);
                                } else {
                                    nonSpace = ScopeSimd::findFirstScaledDiffViolI16(
                                        srcA, srcB, resyncPos, count, scaleA, scaleB, netOff,
                                        m_cfg.invertLogic, m_cfg.invertLogic ? m_vHi : m_vLo);
                                }
                                resyncPos = qMax(resyncPos, nonSpace - 1);
                            }
                            m_histV.clear();
                            m_logicHist.clear();
                            m_histStartSample = firstGlobalSample + quint64(resyncPos);
                            m_totalSamplesFed = m_histStartSample;
                            m_cursor = m_histStartSample;
                            const int slowTo = qMin(count, resyncPos + maxFrameSamples);
                            feedSlowRange(resyncPos, slowTo);
                            pos = slowTo;
                            fastFrameDone = true;
                        }
                    }
                }
            }
        }

        if (!fastFrameDone) {
            const int seedFrom = qMax(0, pos - 1);
            if (m_histV.isEmpty()) {
                m_histStartSample = firstGlobalSample + quint64(seedFrom);
                m_totalSamplesFed = m_histStartSample;
                m_cursor = firstGlobalSample + quint64(qMax(1, pos));
                feedSlowRange(seedFrom, pos);
            }
            const int slowTo = qMin(count, pos + maxFrameSamples);
            feedSlowRange(pos, slowTo);
            pos = slowTo;
        }
    }
}

void SerialBusStreamDecoder::finish()
{
    m_eof = true;
    processLoop();
    flushCompactBatch();
    m_histV.clear();
    m_logicHist.clear();
}

void SerialBusStreamDecoder::processLoop()
{
    if (m_spb < 1.5 || m_logicHist.size() < 2) return;

    const int hasParity = (m_cfg.parity != SerialParity::None) ? 1 : 0;
    const double frameBits = 1.0 + m_cfg.dataBits + hasParity + m_cfg.stopBits;
    const int minSafeMargin = m_eof ? 0 : (m_glitchMinSamples + 1);
    const quint64 safeLimit = (m_totalSamplesFed > quint64(minSafeMargin))
        ? (m_totalSamplesFed - quint64(minSafeMargin)) : m_histStartSample;

    while (m_cursor < safeLimit) {
        const quint8 curLogic = m_logicHist.at(int(m_cursor - m_histStartSample));
        if (m_state == State::ResyncHigh) {
            if (curLogic == 1)
                m_state = State::Idle;
            ++m_cursor;
            continue;
        }

        if (m_cursor <= m_histStartSample) {
            ++m_cursor;
            continue;
        }
        const quint8 prevLogic = m_logicHist.at(int(m_cursor - 1 - m_histStartSample));
        if (!(prevLogic == 1 && curLogic == 0)) {
            ++m_cursor;
            continue;
        }

        // 在 [m_cursor - 1, m_cursor] 之间用线性插值估算精确起始沿
        const double vPrev = sampleAtHistory(m_cursor - 1);
        const double vCur = sampleAtHistory(m_cursor);
        double frac = 0.5;
        const double dv = vCur - vPrev;
        const bool expectedDir = m_cfg.invertLogic ? (dv > 1e-9) : (dv < -1e-9);
        if (expectedDir && std::abs(dv) > 1e-12)
            frac = qBound(0.0, (m_cfg.thresholdV - vPrev) / dv, 1.0);
        const double startExact = double(m_cursor - 1) + frac;

        const double stopSamplePos = startExact + (1.5 + m_cfg.dataBits + hasParity) * m_spb;
        const quint64 stopMidIdx = quint64(qRound64(stopSamplePos));
        const quint64 neededEnd = (m_spb >= 7.0) ? (stopMidIdx + 2ULL) : (stopMidIdx + 1ULL);
        if (neededEnd > safeLimit)
            break; // 等待下一段补全这一帧

        // 起始位中点确认（抗噪声尖峰）
        const quint64 startMidIdx = quint64(qMax<qint64>(qint64(m_histStartSample),
            qRound64(startExact + 0.5 * m_spb)));
        if (startMidIdx >= m_totalSamplesFed) break;
        if (sampleLogicBit(startMidIdx) != 0) {
            ++m_cursor;
            continue;
        }

        // 依次采样数据位
        quint16 value = 0;
        int onesCount = 0;
        for (int bitIdx = 0; bitIdx < m_cfg.dataBits; ++bitIdx) {
            const quint64 idx = quint64(qRound64(startExact + (1.5 + bitIdx) * m_spb));
            const int bit = sampleLogicBit(idx);
            onesCount += bit;
            if (m_cfg.bitOrder == SerialBitOrder::LsbFirst)
                value |= static_cast<quint16>(bit << bitIdx);
            else
                value = static_cast<quint16>((value << 1) | bit);
        }

        // 校验位
        bool parityErr = false;
        if (hasParity) {
            const quint64 pIdx = quint64(qRound64(startExact + (1.5 + m_cfg.dataBits) * m_spb));
            const int pBit = sampleLogicBit(pIdx);
            switch (m_cfg.parity) {
            case SerialParity::Even:  parityErr = (((onesCount + pBit) & 1) != 0); break;
            case SerialParity::Odd:   parityErr = (((onesCount + pBit) & 1) == 0); break;
            case SerialParity::Mark:  parityErr = (pBit != 1); break;
            case SerialParity::Space: parityErr = (pBit != 0); break;
            case SerialParity::None:  break;
            }
        }

        // 停止位（中心采样）
        const int stopBit = sampleLogicBit(stopMidIdx);
        const bool framingErr = (stopBit != 1);
        const bool isBreak = framingErr && (value == 0) && (!hasParity || !parityErr);

        const quint64 startSmp = m_cursor - 1;
        const quint64 endSmp = qMax(startSmp + 1, quint64(qRound64(startExact + frameBits * m_spb)));
        emitFrame(startSmp, endSmp,
                  m_baseTimeMs + startExact * 1000.0 / m_sampleRate,
                  m_baseTimeMs + (startExact + frameBits * m_spb) * 1000.0 / m_sampleRate,
                  value, parityErr && !isBreak, framingErr && !isBreak, isBreak);

        if (framingErr) {
            m_cursor = qMin(safeLimit, stopMidIdx + 1);
            m_state = State::ResyncHigh;
        } else {
            // 停在停止位前中段（保留半个以上停止位容错连续背靠背发包与波特率频偏）
            const quint64 nextAdvance = quint64(qRound64(startExact + (1.0 + m_cfg.dataBits + hasParity + 0.35 * m_cfg.stopBits) * m_spb));
            m_cursor = qMax(m_cursor + 1, nextAdvance);
            m_state = State::Idle;
        }
    }

    if (m_cursor > m_histStartSample + 2)
        trimHistory(m_cursor - 2);
}

namespace SerialDecoder
{
QVector<int> standardBaudRates()
{
    return {1200, 2400, 4800, 9600, 14400, 19200, 38400, 57600,
            115200, 230400, 460800, 921600};
}

double estimateThreshold(const QVector<double> &samples, double *outHysteresis)
{
    if (samples.size() < 4) {
        if (outHysteresis) *outHysteresis = 0.20;
        return 0.0;
    }
    const int step = qMax(1, samples.size() / 8192);
    QVector<double> sorted;
    sorted.reserve((samples.size() + step - 1) / step);
    for (int i = 0; i < samples.size(); i += step)
        sorted.append(samples.at(i));
    std::sort(sorted.begin(), sorted.end());
    const double lo = sorted.at(qBound(0, sorted.size() * 2 / 100, sorted.size() - 1));
    const double hi = sorted.at(qBound(0, sorted.size() * 98 / 100, sorted.size() - 1));
    const double span = hi - lo;
    if (outHysteresis) {
        *outHysteresis = span > 0.1 ? qBound(0.05, span * 0.08, 1.0) : 0.20;
    }
    return 0.5 * (lo + hi);
}

int estimateBaudRate(const QVector<double> &samples, double sampleRate,
                     double thresholdV, double hysteresisV, bool invertLogic,
                     double *outDetectedBaud)
{
    if (outDetectedBaud) *outDetectedBaud = 0.0;
    if (samples.size() < 16 || sampleRate <= 0.0) return 0;

    const double vHi = thresholdV + qMax(0.01, hysteresisV);
    const double vLo = thresholdV - qMax(0.01, hysteresisV);
    int raw = (samples.first() >= thresholdV) ? 1 : 0;
    for (int i = 0; i < samples.size(); ++i) {
        const double v = samples.at(i);
        if (v >= vHi) { raw = 1; break; }
        if (v <= vLo) { raw = 0; break; }
    }
    int lastLogic = invertLogic ? (1 - raw) : raw;
    int runLen = 0;
    bool seenFirstEdge = false;
    QVector<int> runs;
    runs.reserve(512);
    for (int i = 0; i < samples.size(); ++i) {
        const double v = samples.at(i);
        if (v >= vHi) raw = 1;
        else if (v <= vLo) raw = 0;
        const int logic = invertLogic ? (1 - raw) : raw;
        if (logic == lastLogic) {
            ++runLen;
        } else {
            if (seenFirstEdge && runLen >= 2)
                runs.append(runLen);
            seenFirstEdge = true;
            lastLogic = logic;
            runLen = 1;
        }
    }
    if (runs.isEmpty()) return 0;

    std::sort(runs.begin(), runs.end());
    struct Cluster {
        double sum = 0.0;
        int cnt = 0;
        double mean() const { return cnt > 0 ? sum / double(cnt) : 0.0; }
    };
    QVector<Cluster> clusters;
    int startWidth = runs.first();
    Cluster cur;
    for (int r : runs) {
        if (cur.cnt > 0 && double(r) > qMax(double(startWidth) * 1.25, double(startWidth) + 1.0)) {
            clusters.append(cur);
            cur = Cluster{};
            startWidth = r;
        }
        cur.sum += double(r);
        ++cur.cnt;
    }
    if (cur.cnt > 0) clusters.append(cur);

    auto scoreCluster = [&](const Cluster &c) -> double {
        const double t = c.mean();
        if (t < 1.5) return 0.0;
        const double tol = qMax(1.0, 0.22 * t);
        int eligible = 0;
        int matched = 0;
        for (const Cluster &other : clusters) {
            const double rd = other.mean();
            if (rd > 9.5 * t) continue;
            eligible += other.cnt;
            if (rd < 0.75 * t) continue;
            const int k = qBound(1, int(std::round(rd / t)), 9);
            if (std::abs(rd - double(k) * t) <= tol)
                matched += other.cnt;
        }
        if (eligible < qMax(1, (runs.size() + 1) / 2)) return 0.0;
        return double(matched) / double(eligible);
    };

    const int minSupport = (runs.size() >= 4) ? 2 : 1;
    QVector<int> candidates;
    for (int i = 0; i < clusters.size(); ++i) {
        if (clusters.at(i).cnt >= minSupport && clusters.at(i).mean() >= 1.5)
            candidates.append(i);
    }
    if (candidates.isEmpty()) {
        for (int i = 0; i < clusters.size(); ++i) {
            if (clusters.at(i).mean() >= 1.5)
                candidates.append(i);
        }
    }
    if (candidates.isEmpty()) return 0;

    int chosenIdx = -1;
    double bestScore = -1.0;
    for (int idx : candidates) {
        const double sc = scoreCluster(clusters.at(idx));
        if (sc >= 0.75) {
            chosenIdx = idx;
            bestScore = sc;
            break;
        }
        if (sc > bestScore + 1e-6) {
            bestScore = sc;
            chosenIdx = idx;
        }
    }
    // Sparse payloads like 0x33/0xCC/0xF0 may contain only a single 1T bit run
    // while multi-T runs leave 2T scoring below 0.75; retry cnt==1 clusters then.
    if (bestScore < 0.75 && minSupport > 1) {
        for (int i = 0; i < clusters.size(); ++i) {
            if (clusters.at(i).cnt >= minSupport || clusters.at(i).mean() < 1.5)
                continue;
            const double sc = scoreCluster(clusters.at(i));
            if (sc >= 0.75) {
                chosenIdx = i;
                bestScore = sc;
                break;
            }
            if (sc > bestScore + 1e-6) {
                bestScore = sc;
                chosenIdx = i;
            }
        }
    }
    if (chosenIdx < 0) return 0;
    const double avgSamplesPerBit = clusters.at(chosenIdx).mean();
    if (avgSamplesPerBit <= 0.0) return 0;
    const double rawBaud = sampleRate / avgSamplesPerBit;
    if (outDetectedBaud) *outDetectedBaud = rawBaud;

    int bestStd = qRound(rawBaud);
    double bestRelErr = 1e9;
    for (int cand : standardBaudRates()) {
        const double relErr = std::abs(rawBaud - double(cand)) / double(cand);
        if (relErr < bestRelErr) {
            bestRelErr = relErr;
            bestStd = cand;
        }
    }
    return bestRelErr <= 0.12 ? bestStd : qRound(rawBaud);
}

quint16 computeModbusCrc16(const quint8 *data, int len)
{
    quint16 crc = 0xFFFFu;
    if (!data || len <= 0) return crc;
    for (int i = 0; i < len; ++i) {
        crc ^= quint16(data[i]);
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x0001u)
                crc = quint16((crc >> 1) ^ 0xA001u);
            else
                crc = quint16(crc >> 1);
        }
    }
    return crc;
}

QString formatModbusRtuPacket(const QVector<quint8> &bytes, bool *outCrcError)
{
    if (outCrcError) *outCrcError = false;
    const int n = bytes.size();
    if (n < 4) {
        if (n > 0 && outCrcError) *outCrcError = true;
        return n > 0 ? QStringLiteral("Modbus 短帧(%1B < 4B)").arg(n) : QString();
    }

    const quint16 calcCrc = computeModbusCrc16(bytes.constData(), n - 2);
    const quint16 rxCrc = quint16(bytes.at(n - 2)) | (quint16(bytes.at(n - 1)) << 8);
    const bool crcOk = (calcCrc == rxCrc);
    if (!crcOk && outCrcError) *outCrcError = true;

    const quint8 addr = bytes.at(0);
    const quint8 fc = bytes.at(1);
    const QString slaveStr = (addr == 0)
        ? QStringLiteral("广播#0")
        : QStringLiteral("从站#%1").arg(addr);

    auto hex8 = [](quint8 v) -> QString {
        return QStringLiteral("0x") + QStringLiteral("%1").arg(v, 2, 16, QLatin1Char('0')).toUpper();
    };
    auto hex16 = [](quint16 v) -> QString {
        return QStringLiteral("0x") + QStringLiteral("%1").arg(v, 4, 16, QLatin1Char('0')).toUpper();
    };

    QString body;
    if (fc & 0x80u) {
        const quint8 baseFc = fc & 0x7Fu;
        const quint8 exc = (n >= 5) ? bytes.at(2) : 0;
        QString excName;
        switch (exc) {
        case 0x01: excName = QStringLiteral("非法功能码"); break;
        case 0x02: excName = QStringLiteral("非法数据地址"); break;
        case 0x03: excName = QStringLiteral("非法数据值"); break;
        case 0x04: excName = QStringLiteral("从站设备故障"); break;
        case 0x05: excName = QStringLiteral("确认处理中"); break;
        case 0x06: excName = QStringLiteral("从站忙"); break;
        default:   excName = QStringLiteral("异常%1").arg(hex8(exc)); break;
        }
        body = QStringLiteral("[异常 FC=%1] %2").arg(hex8(baseFc), excName);
    } else {
        auto rd16 = [&](int off) -> quint16 {
            return (quint16(bytes.at(off)) << 8) | quint16(bytes.at(off + 1));
        };
        QString fcName;
        switch (fc) {
        case 0x01: fcName = QStringLiteral("01 读线圈"); break;
        case 0x02: fcName = QStringLiteral("02 读离散输入"); break;
        case 0x03: fcName = QStringLiteral("03 读保持寄存器"); break;
        case 0x04: fcName = QStringLiteral("04 读输入寄存器"); break;
        case 0x05: fcName = QStringLiteral("05 写单线圈"); break;
        case 0x06: fcName = QStringLiteral("06 写单寄存器"); break;
        case 0x0F: fcName = QStringLiteral("0F 写多线圈"); break;
        case 0x10: fcName = QStringLiteral("10 写多寄存器"); break;
        default:   fcName = QStringLiteral("FC=%1").arg(hex8(fc)); break;
        }

        if (fc >= 0x01 && fc <= 0x04) {
            const quint8 byteCnt = bytes.at(2);
            if (n >= 5 && int(byteCnt) == n - 5 && !(n == 8 && byteCnt != 3)) {
                QStringList vals;
                if (fc == 0x03 || fc == 0x04) {
                    for (int k = 0; k + 1 < int(byteCnt) && vals.size() < 4; k += 2) {
                        const quint16 rv = rd16(3 + k);
                        vals << QStringLiteral("%1(%2)").arg(hex16(rv)).arg(rv);
                    }
                    if (byteCnt > 8) vals << QStringLiteral("…");
                } else {
                    for (int k = 0; k < int(byteCnt) && vals.size() < 4; ++k) {
                        vals << hex8(bytes.at(3 + k));
                    }
                }
                body = QStringLiteral("[%1] 响应 %2B (%3)").arg(fcName).arg(byteCnt).arg(vals.join(QLatin1Char(' ')));
            } else if (n == 8) {
                body = QStringLiteral("[%1] 请求 起始=%2 数量=%3")
                    .arg(fcName, hex16(rd16(2)))
                    .arg(rd16(4));
            } else {
                body = QStringLiteral("[%1] %2B").arg(fcName).arg(n);
            }
        } else if ((fc == 0x05 || fc == 0x06) && n == 8) {
            body = QStringLiteral("[%1] 地址=%2 值=%3")
                .arg(fcName, hex16(rd16(2)), hex16(rd16(4)));
        } else if ((fc == 0x0F || fc == 0x10) && n == 8) {
            body = QStringLiteral("[%1] 响应 起始=%2 数量=%3")
                .arg(fcName, hex16(rd16(2)))
                .arg(rd16(4));
        } else if ((fc == 0x0F || fc == 0x10) && n >= 9) {
            body = QStringLiteral("[%1] 请求 起始=%2 数量=%3 (%4B)")
                .arg(fcName, hex16(rd16(2)))
                .arg(rd16(4))
                .arg(bytes.at(6));
        } else {
            body = QStringLiteral("[%1] %2B").arg(fcName).arg(n);
        }
    }

    const QString crcTag = crcOk
        ? QStringLiteral("CRC=OK")
        : QStringLiteral("CRC错(收%1!=算%2)").arg(hex16(rxCrc), hex16(calcCrc));
    return QStringLiteral("%1 %2 | %3").arg(slaveStr, body, crcTag);
}

QVector<SerialDecodedPacket> buildPackets(const QVector<SerialDecodedFrame> &frames,
                                          int baudRate, int dataBits,
                                          SerialParity parity, double stopBits,
                                          double packetGapChars,
                                          bool decodeModbusRtu)
{
    QVector<SerialDecodedPacket> packets;
    if (frames.isEmpty()) return packets;

    const double charBits = 1.0 + qBound(5, dataBits, 9) + (parity != SerialParity::None ? 1.0 : 0.0) + qMax(1.0, stopBits);
    const double charMs = charBits * 1000.0 / double(qMax(300, baudRate));
    const double maxGapMs = qMax(0.05, packetGapChars * charMs);

    // 对每个 busId 独立按时间先后聚类，再整体按起始时间排序
    QVector<SerialDecodedPacket> all;
    int activeSlot[2] = {-1, -1};
    double lastEndMs[2] = {0.0, 0.0};

    auto finalizePacket = [&](SerialDecodedPacket &pkt) {
        pkt.hexText = pkt.hexText.trimmed();
        if (decodeModbusRtu && pkt.frameCount > 0) {
            QVector<quint8> mbBytes;
            mbBytes.reserve(qMin(pkt.frameCount, 260));
            for (int fi = pkt.firstFrameIdx; fi < frames.size() && mbBytes.size() < pkt.frameCount; ++fi) {
                const auto &fr = frames.at(fi);
                if (fr.busId != pkt.busId) continue;
                mbBytes.append(static_cast<quint8>(fr.value & 0xFFu));
                if (mbBytes.size() >= 260) break;
            }
            bool crcErr = false;
            pkt.asciiText = formatModbusRtuPacket(mbBytes, &crcErr);
            if (crcErr) {
                ++pkt.errorCount;
                pkt.statusText = (pkt.errorCount == 1)
                    ? QStringLiteral("Modbus CRC错")
                    : QStringLiteral("%1 处错误 (含CRC)").arg(pkt.errorCount);
                return;
            }
        }
        if (pkt.errorCount == 0) pkt.statusText = QStringLiteral("正常");
        else pkt.statusText = QStringLiteral("%1 处错误").arg(pkt.errorCount);
    };

    static constexpr char kHex[] = "0123456789ABCDEF";
    const bool wideHex = (dataBits > 8);

    for (int i = 0; i < frames.size(); ++i) {
        const SerialDecodedFrame &f = frames.at(i);
        const int b = (f.busId == 1) ? 1 : 0;
        const bool startNew = activeSlot[b] < 0 ||
                              (f.startTimeMs - lastEndMs[b] > maxGapMs) ||
                              all[activeSlot[b]].frameCount >= 4096;
        if (startNew) {
            if (activeSlot[b] >= 0) finalizePacket(all[activeSlot[b]]);
            SerialDecodedPacket pkt;
            pkt.busId = b;
            pkt.startTimeMs = f.startTimeMs;
            pkt.endTimeMs = f.endTimeMs;
            pkt.firstFrameIdx = i;
            pkt.frameCount = 0;
            pkt.errorCount = 0;
            pkt.hexText.reserve(64);
            pkt.asciiText.reserve(32);
            activeSlot[b] = all.size();
            all.append(std::move(pkt));
        }
        SerialDecodedPacket &cur = all[activeSlot[b]];
        cur.endTimeMs = f.endTimeMs;
        cur.frameCount += 1;
        if (f.hasError()) ++cur.errorCount;
        if (!cur.hexText.isEmpty()) cur.hexText.append(QLatin1Char(' '));
        const quint16 v = f.value;
        if (wideHex) {
            QChar hbuf[3] = {
                QLatin1Char(kHex[(v >> 8) & 0xFu]),
                QLatin1Char(kHex[(v >> 4) & 0xFu]),
                QLatin1Char(kHex[v & 0xFu])
            };
            cur.hexText.append(hbuf, 3);
        } else {
            QChar hbuf[2] = {
                QLatin1Char(kHex[(v >> 4) & 0xFu]),
                QLatin1Char(kHex[v & 0xFu])
            };
            cur.hexText.append(hbuf, 2);
        }
        const quint8 ch = static_cast<quint8>(v & 0xFFu);
        if (ch >= 0x20 && ch <= 0x7E) cur.asciiText.append(QLatin1Char(char(ch)));
        else if (ch == '\r') cur.asciiText.append(QStringLiteral("\\r"));
        else if (ch == '\n') cur.asciiText.append(QStringLiteral("\\n"));
        else if (ch == '\t') cur.asciiText.append(QStringLiteral("\\t"));
        else cur.asciiText.append(QLatin1Char('.'));
        lastEndMs[b] = f.endTimeMs;
    }
    for (int b = 0; b < 2; ++b) {
        if (activeSlot[b] >= 0) finalizePacket(all[activeSlot[b]]);
    }
    std::sort(all.begin(), all.end(), [](const SerialDecodedPacket &a, const SerialDecodedPacket &b) {
        if (!qFuzzyCompare(1.0 + a.startTimeMs, 1.0 + b.startTimeMs))
            return a.startTimeMs < b.startTimeMs;
        return a.busId < b.busId;
    });
    return all;
}

SerialDecodeResult decodeBuffer(const SerialDecoderConfig &cfg,
                                double sampleRate,
                                double baseTimeMs,
                                const QVector<double> &chAPhys,
                                const QVector<double> &chBPhys,
                                const QVector<double> &rxAPhys,
                                const QVector<double> &rxBPhys)
{
    SerialDecodeResult res;
    if (!cfg.enabled || sampleRate <= 0.0 || cfg.baudRate <= 0 || chAPhys.size() < 4)
        return res;

    res.valid = true;
    res.sampleRate = sampleRate;
    res.samplesPerBit = sampleRate / double(cfg.baudRate);
    if (res.samplesPerBit < 2.0) {
        res.summaryNote = QStringLiteral("采样率过低（%1 点/bit），无法可靠解码").arg(res.samplesPerBit, 0, 'f', 2);
        return res;
    }

    SerialBusStreamDecoder txDec;
    txDec.begin(0, cfg, sampleRate, baseTimeMs);
    const double *negTx = (cfg.differential && chBPhys.size() == chAPhys.size()) ? chBPhys.constData() : nullptr;
    txDec.feed(chAPhys.constData(), negTx, chAPhys.size(), 0);
    txDec.finish();
    res.frames = txDec.takeFrames();

    if (cfg.hasRxBus() && rxAPhys.size() >= 4) {
        SerialBusStreamDecoder rxDec;
        rxDec.begin(1, cfg, sampleRate, baseTimeMs);
        const double *negRx = (cfg.differential && rxBPhys.size() == rxAPhys.size()) ? rxBPhys.constData() : nullptr;
        rxDec.feed(rxAPhys.constData(), negRx, rxAPhys.size(), 0);
        rxDec.finish();
        const QVector<SerialDecodedFrame> rxFrames = rxDec.takeFrames();
        QVector<SerialDecodedFrame> merged;
        merged.reserve(res.frames.size() + rxFrames.size());
        std::merge(res.frames.cbegin(), res.frames.cend(),
                   rxFrames.cbegin(), rxFrames.cend(),
                   std::back_inserter(merged),
                   [](const SerialDecodedFrame &a, const SerialDecodedFrame &b) {
            if (!qFuzzyCompare(1.0 + a.startTimeMs, 1.0 + b.startTimeMs))
                return a.startTimeMs < b.startTimeMs;
            return a.busId < b.busId;
        });
        res.frames = std::move(merged);
    }

    res.packets = buildPackets(res.frames, cfg.baudRate, cfg.dataBits,
                               cfg.parity, cfg.stopBits, cfg.packetGapChars,
                               cfg.decodeModbusRtu);
    return res;
}

namespace {

class StreamChannelConditioner
{
public:
    void init(const SerialDecoder::RawChannelInput &in)
    {
        m_gnd = (in.cparams.coupling == CouplingMode::GND);
        m_scale = ScopeDsp::effectiveScale(in.cparams);
        m_off = in.cparams.offsetV;
        m_softAc = (!m_gnd && in.cparams.coupling == CouplingMode::AC && !in.cparams.hardwareAcApplied);
        m_meanCode = 0.0;
        const int effN = in.effectiveCount();
        if (m_softAc && effN > 0) {
            qint16 mn = 0, mx = 0;
            qint64 sum = 0;
            ScopeSimd::minMaxSumI16(in.samples.constData(), effN, mn, mx, sum);
            m_meanCode = double(sum) / double(effN);
        }

        m_bwEnabled = (!m_gnd && effN >= 3 &&
                       in.cparams.bwLimitHz > 0 && in.cparams.sampleRate > 0.0 &&
                       double(in.cparams.bwLimitHz) < in.cparams.sampleRate * 0.48);
        if (m_bwEnabled) {
            constexpr double kPi = 3.14159265358979323846;
            const double k = std::tan(kPi * double(in.cparams.bwLimitHz) / in.cparams.sampleRate);
            const double norm = 1.0 / (1.0 + std::sqrt(2.0) * k + k * k);
            m_b0 = k * k * norm;
            m_b1 = 2.0 * m_b0;
            m_b2 = m_b0;
            m_a1 = 2.0 * (k * k - 1.0) * norm;
            m_a2 = (1.0 - std::sqrt(2.0) * k + k * k) * norm;
        }
        m_baseSet = false;
        m_base = 0.0;
        m_x1 = m_x2 = m_y1 = m_y2 = 0.0;
    }

    void convertChunk(const qint16 *src, int n, QVector<double> &dst)
    {
        dst.resize(n);
        if (n <= 0 || !src) return;
        if (m_gnd) {
            std::fill(dst.begin(), dst.end(), 0.0);
            return;
        }
        double *out = dst.data();
        if (!m_bwEnabled) {
            const double off = m_softAc ? (-m_meanCode * m_scale) : m_off;
            ScopeSimd::convertI16ToDouble(src, out, n, m_scale, off);
            return;
        }

        for (int i = 0; i < n; ++i) {
            const double v = m_softAc
                ? ((double(src[i]) - m_meanCode) * m_scale)
                : (double(src[i]) * m_scale + m_off);
            if (!m_baseSet) {
                m_base = v;
                m_baseSet = true;
            }
            const double x0 = v - m_base;
            const double y0 = m_b0 * x0 + m_b1 * m_x1 + m_b2 * m_x2 - m_a1 * m_y1 - m_a2 * m_y2;
            m_x2 = m_x1;
            m_x1 = x0;
            m_y2 = m_y1;
            m_y1 = y0;
            out[i] = m_base + y0;
        }
    }

private:
    bool m_gnd = false;
    bool m_softAc = false;
    bool m_bwEnabled = false;
    bool m_baseSet = false;
    double m_scale = 1.0;
    double m_off = 0.0;
    double m_meanCode = 0.0;
    double m_b0 = 0.0, m_b1 = 0.0, m_b2 = 0.0, m_a1 = 0.0, m_a2 = 0.0;
    double m_base = 0.0, m_x1 = 0.0, m_x2 = 0.0, m_y1 = 0.0, m_y2 = 0.0;
};

void decodeRawBusStream(int busId,
                        const SerialDecoderConfig &cfg,
                        double sampleRate,
                        double baseTimeMs,
                        const SerialDecoder::RawChannelInput &posIn,
                        const SerialDecoder::RawChannelInput *negIn,
                        QVector<SerialDecodedFrame> &outFrames)
{
    const int total = posIn.effectiveCount();
    const bool useDiff = negIn && (negIn->effectiveCount() == total);
    SerialBusStreamDecoder dec;
    dec.begin(busId, cfg, sampleRate, baseTimeMs);

    // 单端无滤波直流/硬件AC 零拷贝 int16 直通快路径（AVX2 空闲跳扫）
    const bool gnd = (posIn.cparams.coupling == CouplingMode::GND);
    const bool softAc = (!gnd && posIn.cparams.coupling == CouplingMode::AC && !posIn.cparams.hardwareAcApplied);
    const bool bwEnabled = (!gnd && total >= 3 &&
                            posIn.cparams.bwLimitHz > 0 && posIn.cparams.sampleRate > 0.0 &&
                            double(posIn.cparams.bwLimitHz) < posIn.cparams.sampleRate * 0.48);
    if (!useDiff && !gnd && !softAc && !bwEnabled) {
        const double scale = ScopeDsp::effectiveScale(posIn.cparams);
        dec.feedRawI16(posIn.samples.constData(), total, 0, scale, posIn.cparams.offsetV);
        dec.finish();
        outFrames = dec.takeFrames();
        return;
    }
    if (useDiff && !gnd && !softAc && !bwEnabled) {
        const bool negGnd = (negIn->cparams.coupling == CouplingMode::GND);
        const bool negSoftAc = (!negGnd && negIn->cparams.coupling == CouplingMode::AC && !negIn->cparams.hardwareAcApplied);
        const bool negBw = (!negGnd && total >= 3 &&
                            negIn->cparams.bwLimitHz > 0 && negIn->cparams.sampleRate > 0.0 &&
                            double(negIn->cparams.bwLimitHz) < negIn->cparams.sampleRate * 0.48);
        if (!negGnd && !negSoftAc && !negBw) {
            const double scaleA = ScopeDsp::effectiveScale(posIn.cparams);
            const double scaleB = ScopeDsp::effectiveScale(negIn->cparams);
            dec.feedDiffRawI16(posIn.samples.constData(), scaleA, posIn.cparams.offsetV,
                               negIn->samples.constData(), scaleB, negIn->cparams.offsetV,
                               total, 0);
            dec.finish();
            outFrames = dec.takeFrames();
            return;
        }
    }

    StreamChannelConditioner condPos;
    condPos.init(posIn);
    StreamChannelConditioner condNeg;
    if (useDiff) condNeg.init(*negIn);

    constexpr int kChunk = 65536;
    QVector<double> bufPos;
    QVector<double> bufNeg;
    const qint16 *rawPos = posIn.samples.constData();
    const qint16 *rawNeg = useDiff ? negIn->samples.constData() : nullptr;

    for (int off = 0; off < total; off += kChunk) {
        const int n = qMin(kChunk, total - off);
        condPos.convertChunk(rawPos + off, n, bufPos);
        const double *negPtr = nullptr;
        if (useDiff && rawNeg) {
            condNeg.convertChunk(rawNeg + off, n, bufNeg);
            negPtr = bufNeg.constData();
        }
        dec.feed(bufPos.constData(), negPtr, n, quint64(off));
    }
    dec.finish();
    outFrames = dec.takeFrames();
}

} // namespace

SerialDecodeResult decodeRawCapture(
    const SerialDecoderConfig &cfg,
    double sampleRate,
    double baseTimeMs,
    const RawChannelInput &chA,
    const RawChannelInput &chB,
    const RawChannelInput &rxA,
    const RawChannelInput &rxB)
{
    SerialDecodeResult res;
    if (!cfg.enabled || sampleRate <= 0.0 || cfg.baudRate <= 0 || chA.effectiveCount() < 4)
        return res;

    res.valid = true;
    res.sampleRate = sampleRate;
    res.samplesPerBit = sampleRate / double(cfg.baudRate);
    if (res.samplesPerBit < 2.0) {
        res.summaryNote = QStringLiteral("采样率过低（%1 点/bit），无法可靠解码").arg(res.samplesPerBit, 0, 'f', 2);
        return res;
    }

    const SerialDecoder::RawChannelInput *negTx =
        (cfg.differential && chB.effectiveCount() == chA.effectiveCount()) ? &chB : nullptr;
    const bool doRx = cfg.hasRxBus() && rxA.effectiveCount() >= 4;
    const SerialDecoder::RawChannelInput *negRx =
        (doRx && cfg.differential && rxB.effectiveCount() == rxA.effectiveCount()) ? &rxB : nullptr;

    if (doRx && chA.effectiveCount() >= 65536) {
        QVector<SerialDecodedFrame> rxFrames;
        std::thread rxThread([&]() {
            decodeRawBusStream(1, cfg, sampleRate, baseTimeMs, rxA, negRx, rxFrames);
        });
        decodeRawBusStream(0, cfg, sampleRate, baseTimeMs, chA, negTx, res.frames);
        rxThread.join();
        QVector<SerialDecodedFrame> merged;
        merged.reserve(res.frames.size() + rxFrames.size());
        std::merge(res.frames.cbegin(), res.frames.cend(),
                   rxFrames.cbegin(), rxFrames.cend(),
                   std::back_inserter(merged),
                   [](const SerialDecodedFrame &a, const SerialDecodedFrame &b) {
            if (!qFuzzyCompare(1.0 + a.startTimeMs, 1.0 + b.startTimeMs))
                return a.startTimeMs < b.startTimeMs;
            return a.busId < b.busId;
        });
        res.frames = std::move(merged);
    } else {
        decodeRawBusStream(0, cfg, sampleRate, baseTimeMs, chA, negTx, res.frames);
        if (doRx) {
            QVector<SerialDecodedFrame> rxFrames;
            decodeRawBusStream(1, cfg, sampleRate, baseTimeMs, rxA, negRx, rxFrames);
            QVector<SerialDecodedFrame> merged;
            merged.reserve(res.frames.size() + rxFrames.size());
            std::merge(res.frames.cbegin(), res.frames.cend(),
                       rxFrames.cbegin(), rxFrames.cend(),
                       std::back_inserter(merged),
                       [](const SerialDecodedFrame &a, const SerialDecodedFrame &b) {
                if (!qFuzzyCompare(1.0 + a.startTimeMs, 1.0 + b.startTimeMs))
                    return a.startTimeMs < b.startTimeMs;
                return a.busId < b.busId;
            });
            res.frames = std::move(merged);
        }
    }

    res.packets = buildPackets(res.frames, cfg.baudRate, cfg.dataBits,
                               cfg.parity, cfg.stopBits, cfg.packetGapChars,
                               cfg.decodeModbusRtu);
    return res;
}

SerialDecodeResult decodeSmbRecording(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel,
    const std::function<void(int percent)> &onProgress)
{
    std::function<void(const FullDecodeProgressInfo &)> wrapped;
    if (onProgress) {
        wrapped = [onProgress](const FullDecodeProgressInfo &info) {
            onProgress(info.percent);
        };
    }
    return decodeSmbRecordingEx(record, cfg, scaling, triggerTimeMs, cancel, wrapped, nullptr, false);
}

SerialDecodeResult decodeSmbRecordingEx(
    const SmbReplayRecording &record,
    const SerialDecoderConfig &cfg,
    const std::array<ChannelScaling, 32> &scaling,
    double triggerTimeMs,
    const std::atomic_bool *cancel,
    const std::function<void(const FullDecodeProgressInfo &info)> &onProgress,
    const std::function<void(const std::shared_ptr<const SerialDecodeStore> &store)> &onStoreReady,
    bool usePersistentCache,
    bool forceReparse)
{
    return SmbProtocolEngine::decodeSerialRecording(
        record, cfg, scaling, triggerTimeMs, cancel, onProgress, onStoreReady, usePersistentCache, forceReparse);
}

void synthesizeTestWaveform(SerialProtocol protocol,
                            const QByteArray &txBytes,
                            const QByteArray &rxBytes,
                            int baudRate,
                            double sampleRate,
                            SerialParity parity,
                            double stopBits,
                            QVector<double> &outChA,
                            QVector<double> &outChB,
                            QVector<double> &outRxA,
                            QVector<double> &outRxB,
                            bool injectHighZNoise,
                            bool injectParityErrOnFirst,
                            bool injectFrameErrOnSecond)
{
    const double spb = sampleRate / double(qMax(300, baudRate));
    const int idleLead = qMax(20, int(std::round(4.0 * spb)));
    const int idleTrail = qMax(20, int(std::round(6.0 * spb)));
    const int hasParity = (parity != SerialParity::None) ? 1 : 0;
    const double frameBits = 1.0 + 8.0 + hasParity + stopBits;
    const int rxOffsetSamples = qMax(10, int(std::round(3.0 * spb)));

    auto buildLogicStream = [&](const QByteArray &bytes, int leadZeroSamples,
                                bool errParity0, bool errFrame1,
                                QVector<int> &logicOut) {
        const int estBits = int(bytes.size()) * int(std::ceil(frameBits + 1.0)) + 20;
        const int totalSamples = leadZeroSamples + idleLead + int(std::ceil(estBits * spb)) + idleTrail;
        logicOut.fill(1, totalSamples);
        // 标记空闲/驱动区：High-Z 段设为 -1（仅 485 injectHighZNoise 时用到）
        double pos = double(leadZeroSamples + idleLead);
        for (int bi = 0; bi < bytes.size(); ++bi) {
            const quint8 b = static_cast<quint8>(bytes.at(bi));
            QVector<int> bits;
            bits.append(0); // Start bit
            int ones = 0;
            for (int k = 0; k < 8; ++k) {
                const int bit = (b >> k) & 1;
                ones += bit;
                bits.append(bit);
            }
            if (hasParity) {
                int pBit = 0;
                switch (parity) {
                case SerialParity::Even:  pBit = (ones & 1); break;
                case SerialParity::Odd:   pBit = 1 - (ones & 1); break;
                case SerialParity::Mark:  pBit = 1; break;
                case SerialParity::Space: pBit = 0; break;
                case SerialParity::None:  break;
                }
                if (bi == 0 && errParity0) pBit = 1 - pBit;
                bits.append(pBit);
            }
            const int stopSteps = int(std::ceil(stopBits));
            for (int s = 0; s < stopSteps; ++s) {
                bits.append((bi == 1 && errFrame1 && s == 0) ? 0 : 1);
            }
            const int bitCount = bits.size();
            for (int k = 0; k < bitCount; ++k) {
                const int i0 = qMax(0, int(std::round(pos + k * spb)));
                const int i1 = qMin(totalSamples, int(std::round(pos + (k + 1) * spb)));
                for (int idx = i0; idx < i1; ++idx) logicOut[idx] = bits.at(k);
            }
            pos += (frameBits + 0.35) * spb;
            if (bi + 1 == bytes.size() / 2 && bytes.size() >= 4)
                pos += 5.0 * spb; // 在中间制造包间隔用于测试分包
        }
        return totalSamples;
    };

    QVector<int> txLogic;
    buildLogicStream(txBytes, 0, injectParityErrOnFirst, injectFrameErrOnSecond, txLogic);
    const int n = txLogic.size();

    QVector<int> rxLogic;
    if (protocol == SerialProtocol::Rs422 && !rxBytes.isEmpty()) {
        buildLogicStream(rxBytes, rxOffsetSamples, false, false, rxLogic);
        while (rxLogic.size() < n) rxLogic.append(1);
    }

    auto emitPhysical = [&](const QVector<int> &logic, int len,
                            QVector<double> &posOut, QVector<double> &negOut) {
        posOut.resize(len);
        negOut.clear();
        if (protocol == SerialProtocol::UartTtl) {
            for (int i = 0; i < len; ++i)
                posOut[i] = logic.at(i) ? 3.3 : 0.0;
        } else if (protocol == SerialProtocol::Rs232) {
            for (int i = 0; i < len; ++i)
                posOut[i] = logic.at(i) ? -9.0 : 9.0;
        } else {
            // RS-485 / RS-422 差分信号（中点共模 +1.65V，差分幅值 ±2.2V）
            negOut.resize(len);
            for (int i = 0; i < len; ++i) {
                if (injectHighZNoise && i < idleLead - 3) {
                    // 高阻浮空区间 + ±0.06V 噪声，及 1~2 点尖峰干扰
                    const double n0 = ((i * 37) % 13 - 6) * 0.01;
                    posOut[i] = 1.65 + n0;
                    negOut[i] = 1.65 - n0;
                    if (i == idleLead / 2 || i == idleLead / 2 + 1) {
                        posOut[i] = 0.2;
                        negOut[i] = 3.0;
                    }
                } else {
                    const double diff = logic.at(i) ? 2.2 : -2.2;
                    posOut[i] = 1.65 + 0.5 * diff;
                    negOut[i] = 1.65 - 0.5 * diff;
                }
            }
        }
    };

    emitPhysical(txLogic, n, outChA, outChB);
    if (protocol == SerialProtocol::Rs422 && !rxLogic.isEmpty()) {
        emitPhysical(rxLogic, rxLogic.size(), outRxA, outRxB);
    } else {
        outRxA.clear();
        outRxB.clear();
    }
}
} // namespace SerialDecoder
