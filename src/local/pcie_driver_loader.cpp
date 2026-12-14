#include "pcie_driver_loader.h"

#include <QCoreApplication>
#include <QDir>
#include <QLibrary>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>

#if defined(Q_OS_WIN) && !defined(_WIN64)
#define WD_API_CALL __stdcall
#else
#define WD_API_CALL
#endif

namespace {

using ViStatus = int32_t;
using ViUInt8  = uint8_t;
using ViUInt16 = uint16_t;
using ViUInt32 = uint32_t;
using ViInt16  = int16_t;
using ViInt32  = int32_t;
using ViReal64 = double;

#pragma pack(push, 1)
struct Daq2DeviceInfoRaw {
    ViUInt16 VendorID;
    ViUInt16 DeviceType;
    ViUInt16 HWVersion;
    ViUInt16 APIVersion;
    ViUInt16 CardRange;
    ViUInt16 ADChCount;
    ViUInt16 DAChCount;
    ViUInt16 IOChCount;
    ViUInt16 CNTChCount;
    ViUInt16 ChFIFOMaxSize;
    ViUInt16 ClkMask;
    ViUInt16 RangeMask;
    ViUInt32 CapaMask;
};
#pragma pack(pop)

// 对齐 Linux sdk_src/WDDAQ2.h 中 DAQ2_RAW_STREAM / DAQ2_RAW_BLOCK 零拷贝直读结构体
using Daq2RawStreamCompat = PcieDriverUtil::Daq2RawStream;
using Daq2RawBlockCompat = PcieDriverUtil::Daq2RawBlock;
static_assert(sizeof(Daq2RawStreamCompat) == 40, "Daq2RawStream ABI size must match DAQ2_RAW_STREAM");
static_assert(sizeof(Daq2RawBlockCompat) == 24, "Daq2RawBlock ABI size must match DAQ2_RAW_BLOCK");

constexpr uint16_t kDaq2Clk1000KHz = (1u << 0);
constexpr uint16_t kDaq2Clk500KHz  = (1u << 1);
constexpr uint16_t kDaq2Clk250KHz  = (1u << 2);
constexpr uint16_t kDaq2Clk100KHz  = (1u << 3);
constexpr uint16_t kDaq2Clk50KHz   = (1u << 4);
constexpr uint16_t kDaq2Clk25KHz   = (1u << 5);
constexpr uint16_t kDaq2Clk10KHz   = (1u << 6);
constexpr uint16_t kDaq2Clk5KHz    = (1u << 7);

constexpr uint16_t kDaq2CapCoupling = (1u << 0);

static const board_range_desc_t kWd7104Ranges[] = {
    {FRAME_RANGE_40V,  0, 0, 40000000u, 49295800u},
    {FRAME_RANGE_20V,  0, 0, 20000000u, 24752500u},
    {FRAME_RANGE_10V,  0, 0, 10000000u, 12393800u},
    {FRAME_RANGE_5V,   0, 0,  5000000u,  6578900u},
    {FRAME_RANGE_2_5V, 1, 0,  2500000u,  3105000u},
    {FRAME_RANGE_1V,   1, 0,  1000000u,  1237600u},
    {FRAME_RANGE_0_5V, 1, 0,   500000u,   619700u},
    {FRAME_RANGE_0_2V, 1, 0,   200000u,   348300u},
    {FRAME_RANGE_0_1V, 1, 0,   100000u,   174600u},
};

static const uint32_t kWd7104Rates[] = {
    125000000u, 100000000u, 62500000u, 50000000u, 25000000u, 20000000u,
    10000000u,   5000000u,  2000000u,  1000000u,   500000u,   250000u,
    100000u,       50000u,    10000u,     5000u
};

uint32_t popcount32(uint32_t x)
{
    uint32_t c = 0;
    while (x) {
        x &= (x - 1u);
        ++c;
    }
    return c;
}

int16_t voltageToRaw16(double volts, double fullScaleV)
{
    if (fullScaleV <= 1e-9) return 0;
    const double scaled = std::lrint((volts / fullScaleV) * 32768.0);
    if (scaled <= -32768.0) return -32768;
    if (scaled >= 32767.0) return 32767;
    return int16_t(scaled);
}

QStringList candidateLibraryPaths(const char *envVar, const QString &winBaseName, const QString &linuxLibName)
{
    const QByteArray env = qgetenv(envVar);
    const QString envPath = env.isEmpty() ? QString() : QString::fromLocal8Bit(env);
    const QString appDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_WIN
    const bool isWin = true;
#else
    const bool isWin = false;
#endif
    return PcieDriverUtil::candidateDriverLibraryPaths(envPath, winBaseName, linuxLibName, appDir, isWin);
}

// ============================================================================
// 高速 4 路 PCIe 采集卡驱动适配（WDOSC.dll / libWDOSC.so）
// ============================================================================
class Wd7104LocalDriver final : public ILocalBoardDriver
{
public:
    ~Wd7104LocalDriver() override { close(); }

    bool open(QString *diagOut)
    {
        const QStringList candidates = candidateLibraryPaths(
            "WD7104_LIB_PATH", QStringLiteral("WDOSC"), QStringLiteral("libWDOSC.so"));
        QString lastErr;
        for (const QString &path : candidates) {
            m_lib.setFileName(path);
            if (m_lib.load()) {
                m_libPath = m_lib.fileName();
                break;
            }
            lastErr = m_lib.errorString();
        }
        if (!m_lib.isLoaded()) {
            if (diagOut) *diagOut = QStringLiteral("高速 4 路驱动未加载（%1）").arg(lastErr);
            return false;
        }

        auto loadReq = [this](auto &fn, const char *sym) -> bool {
            fn = reinterpret_cast<typename std::remove_reference<decltype(fn)>::type>(m_lib.resolve(sym));
            return fn != nullptr;
        };
        auto loadOpt = [this](auto &fn, const char *sym) {
            fn = reinterpret_cast<typename std::remove_reference<decltype(fn)>::type>(m_lib.resolve(sym));
        };

        const bool ok =
            loadReq(m_fn.AutoConnectToFirst, "WDOSC_AutoConnectToFirst") &&
            loadReq(m_fn.Close, "WDOSC_Close") &&
            loadReq(m_fn.StopSample, "WDOSC_StopSample") &&
            loadReq(m_fn.SoftTrgIt, "WDOSC_SoftTrgIt") &&
            loadReq(m_fn.GetSampleStatus, "WDOSC_GetSampleStatus") &&
            loadReq(m_fn.SetTrgMode, "WDOSC_SetTrgMode") &&
            loadReq(m_fn.GetSampleAddr, "WDOSC_GetSampleAddr") &&
            loadReq(m_fn.SetInputResisEn, "WDOSC_SetInputResisEn") &&
            loadReq(m_fn.SetACDC, "WDOSC_SetACDC") &&
            loadReq(m_fn.SetRange, "WDOSC_SetRange") &&
            loadReq(m_fn.SetSampleClk, "WDOSC_SetSampleClk") &&
            loadReq(m_fn.ADCCLK_DIV, "WDOSC_ADCCLK_DIV") &&
            loadReq(m_fn.SetSampleLength, "WDOSC_SetSampleLength") &&
            loadReq(m_fn.SetSampleModule, "WDOSC_SetSampleModule") &&
            loadReq(m_fn.SetPlusWidth, "WDOSC_SetPlusWidth") &&
            loadReq(m_fn.SetChTrg, "WDOSC_SetChTrg") &&
            loadReq(m_fn.EnTrg, "WDOSC_EnTrg") &&
            loadReq(m_fn.ImmSample, "WDOSC_ImmSample") &&
            loadReq(m_fn.FIFO_Clear_AllCh, "WDOSC_FIFO_Clear_AllCh") &&
            loadReq(m_fn.FIFO_Count_AllCh, "WDOSC_FIFO_Count_AllCh") &&
            loadReq(m_fn.FIFO_ReadVoltage_ALLCh16, "WDOSC_FIFO_ReadVoltage_ALLCh16") &&
            loadReq(m_fn.ReadVoltage_ALLCh, "WDOSC_ReadVoltage_ALLCh");

        if (!ok) {
            if (diagOut) *diagOut = QStringLiteral("高速 4 路驱动缺少必需导出符号（%1）").arg(m_libPath);
            m_lib.unload();
            return false;
        }

        loadOpt(m_fn.SetChEnable, "WDOSC_SetChEnable");
        loadOpt(m_fn.SetZeroTOHW, "WDOSC_SetZeroTOHW");
        loadOpt(m_fn.SoftTrgNow, "WDOSC_SoftTrgNow");
        loadOpt(m_fn.ReadVoltageByEndAddr, "WDOSC_ReadVoltageByEndAddr");
        loadOpt(m_fn.ReadRaw16ByEndAddr, "WDOSC_ReadRaw16ByEndAddr");
        loadOpt(m_fn.FIFO_ReadRaw16Direct, "WDOSC_FIFO_ReadRaw16Direct");
        loadOpt(m_fn.Debug_ReadReg32, "WDOSC_Debug_ReadReg32");
        loadOpt(m_fn.Debug_WriteReg32, "WDOSC_Debug_WriteReg32");
        loadOpt(m_fn.ReadZero, "WDOSC_ReadZero");
        loadOpt(m_fn.ReadGain, "WDOSC_ReadGain");
        loadOpt(m_fn.ReadZero_SYS, "WDOSC_ReadZero_SYS");
        loadOpt(m_fn.ReadZero_G, "WDOSC_ReadZero_G");

        if (m_fn.AutoConnectToFirst(&m_handle) != 0) {
            if (diagOut) *diagOut = QStringLiteral("未发现高速 4 路 PCIe 板卡");
            m_lib.unload();
            return false;
        }
        m_connected = true;
        loadGlobalCalibration();
        if (diagOut) *diagOut = QStringLiteral("已连接高速 4 路 PCIe 板卡（%1）").arg(m_libPath);
        return true;
    }

    uint16_t boardId() const override { return FRAME_BOARD_ID_WD7104; }
    uint8_t cardRange() const override { return FRAME_CARD_RANGE_WD7104; }
    QString boardModelName() const override { return QStringLiteral("WD7104"); }
    QString driverLibraryPath() const override { return m_libPath; }

    void fillCaps(board_caps_t &caps) const override
    {
        std::memset(&caps, 0, sizeof(caps));
        caps.board_id = FRAME_BOARD_ID_WD7104;
        caps.card_range = FRAME_CARD_RANGE_WD7104;
        caps.analog_channels = 4u;
        caps.cap_flags = FRAME_BOARD_CAP_ACDC_COUPLING | FRAME_BOARD_CAP_GND_COUPLING |
                         FRAME_BOARD_CAP_IMP_50OHM | FRAME_BOARD_CAP_RATE_HZ_CMD |
                         FRAME_BOARD_CAP_PREVIEW_ONLY_HIGH_RATE;
        caps.max_sample_len_k = 65532u;
        caps.range_count = uint8_t(sizeof(kWd7104Ranges) / sizeof(kWd7104Ranges[0]));
        caps.rate_count  = uint8_t(sizeof(kWd7104Rates) / sizeof(kWd7104Rates[0]));
        std::memcpy(caps.ranges, kWd7104Ranges, sizeof(kWd7104Ranges));
        std::memcpy(caps.rates_hz, kWd7104Rates, sizeof(kWd7104Rates));
    }

    static const board_range_desc_t *findRange(uint8_t code)
    {
        for (const auto &r : kWd7104Ranges) {
            if (r.range_code == code) return &r;
        }
        return nullptr;
    }

    static bool rateToClkDiv(uint32_t rate, uint16_t &clockOut, uint16_t &divOut)
    {
        if (!rate) return false;
        const unsigned preferred = (rate == 25000000u) ? 0u : 1u;
        for (unsigned attempt = 0; attempt < 2u; ++attempt) {
            const uint16_t src = uint16_t(preferred ^ attempt);
            const uint32_t base = src ? 100000000u : 125000000u;
            if (base % rate != 0u || base / rate > 65536u) continue;
            clockOut = src;
            divOut = uint16_t(base / rate - 1u);
            return true;
        }
        return false;
    }

    double channelNominalV(uint8_t rangeCode) const override
    {
        const auto *r = findRange(rangeCode);
        return r ? double(r->nominal_uv) / 1e6 : 10.0;
    }

    double channelScaleVPerLsb(uint32_t, uint8_t rangeCode) const override
    {
        const auto *r = findRange(rangeCode);
        return r ? (double(r->full_scale_uv) / (1e6 * 32768.0)) : (12.3938 / 32768.0);
    }

    bool isRateSupported(uint32_t rateHz) const override
    {
        uint16_t clk = 0, div = 0;
        return rateToClkDiv(rateHz, clk, div);
    }

    int validateFrontend(uint32_t chMask, const uint8_t *ranges,
                         uint32_t acMask, uint32_t gndMask, uint32_t imp50OhmMask) const override
    {
        if (acMask & gndMask) return FRAME_STATUS_BAD_PARAM;
        if (((acMask | gndMask | imp50OhmMask) >> 4) != 0u || (imp50OhmMask & acMask) != 0u)
            return FRAME_STATUS_BAD_PARAM;
        for (uint32_t ch = 0; ch < 4u; ++ch) {
            const uint32_t bit = 1u << ch;
            if (!(bit & (chMask | imp50OhmMask))) continue;
            const auto *desc = findRange(ranges[ch]);
            if (!desc || ((imp50OhmMask & bit) && !(desc->flags & FRAME_RANGE_FLAG_ALLOW_50OHM)))
                return FRAME_STATUS_BAD_PARAM;
        }
        return FRAME_STATUS_OK;
    }

    int configure(const LocalAcqConfig &cfg, bool force) override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        uint16_t clock = 0, divider = 0;
        if (!rateToClkDiv(cfg.sampleRateHz, clock, divider)) return FRAME_STATUS_UNSUPPORTED;
        const int feStatus = validateFrontend(cfg.channelMask, cfg.rangeCode.data(),
                                              cfg.acMask, cfg.gndMask, cfg.imp50OhmMask);
        if (feStatus != FRAME_STATUS_OK) return feStatus;
        if (!checkBarAlive()) return FRAME_STATUS_IO_ERROR;
        if (m_fn.StopSample(m_handle) != 0) return FRAME_STATUS_IO_ERROR;

        for (uint16_t ch = 0; ch < 4u; ++ch) {
            const uint32_t bit = 1u << ch;
            const bool en = (cfg.channelMask & bit) != 0u;
            if (!en) {
                if (m_fn.SetInputResisEn(m_handle, ch, 0) != 0) return FRAME_STATUS_IO_ERROR;
                m_lastLowImp[ch] = 0u;
                continue;
            }
            const auto *desc = findRange(cfg.rangeCode[ch]);
            if (!desc) return FRAME_STATUS_BAD_PARAM;
            const uint16_t rangeIdx = uint16_t(desc - kWd7104Ranges);
            const uint16_t coupling = (cfg.gndMask & bit) ? 2u : uint16_t((cfg.acMask >> ch) & 1u);
            const uint16_t lowImp   = (cfg.imp50OhmMask & bit) ? 1u : 0u;
            if ((!lowImp && m_fn.SetInputResisEn(m_handle, ch, 0) != 0) ||
                m_fn.SetACDC(m_handle, ch, coupling) != 0 ||
                m_fn.SetRange(m_handle, ch, rangeIdx) != 0 ||
                (lowImp && m_fn.SetInputResisEn(m_handle, ch, 1) != 0)) {
                return FRAME_STATUS_IO_ERROR;
            }
            m_lastRangeIdx[ch] = rangeIdx;
            m_lastLowImp[ch] = uint8_t(lowImp);
        }

        if (m_fn.SetSampleClk(m_handle, clock) != 0 ||
            m_fn.ADCCLK_DIV(m_handle, divider) != 0) {
            return FRAME_STATUS_IO_ERROR;
        }
        m_lastClock = clock;
        if (m_fn.SetZeroTOHW) {
            (void)m_fn.SetZeroTOHW(m_handle);
        }
        if (cfg.acqMode == 0 && m_fn.SetSampleLength(m_handle, cfg.sampleLenUnits, cfg.postTrgUnits) != 0)
            return FRAME_STATUS_IO_ERROR;

        // WD7104: 1 = 定长触发采集, 0 = 连续 FIFO 采集
        if (m_fn.SetSampleModule(m_handle, uint16_t(cfg.acqMode ? 0u : 1u)) != 0)
            return FRAME_STATUS_IO_ERROR;
        if (m_fn.SetTrgMode(m_handle, 0) != 0)
            return FRAME_STATUS_IO_ERROR;

        if (m_fn.SetChEnable) {
            for (uint16_t ch = 0; ch < 4u; ++ch) {
                const bool en = ((cfg.channelMask & (1u << ch)) != 0u) || (cfg.acqMode == 0 && ch == 0);
                if (m_fn.SetChEnable(m_handle, ch, uint16_t(en ? 1u : 0u)) != 0)
                    return FRAME_STATUS_IO_ERROR;
            }
        }

        if (cfg.acqMode == 0 && cfg.trgMode != 0 && !force) {
            if (cfg.trgEdge == FRAME_TRIG_EDGE_NEG_PULSE || cfg.trgEdge == FRAME_TRIG_EDGE_POS_PULSE) {
                const uint32_t bot = std::max<uint32_t>(1u, std::min<uint32_t>(65535u, (uint32_t(cfg.pulseBot01Us) * 125u + 13u) / 26u));
                const uint32_t top = std::max<uint32_t>(1u, std::min<uint32_t>(65535u, (uint32_t(cfg.pulseTop01Us) * 125u + 13u) / 26u));
                if (m_fn.SetPlusWidth(m_handle, uint16_t(bot), uint16_t(top)) != 0)
                    return FRAME_STATUS_IO_ERROR;
            }
            // 旧版 libWDOSC.so / WDOSC.dll（无 WDOSC_ReadRaw16ByEndAddr）在负触发电平时可能截断为 0，
            // 需按 EPCS 校准数据重新计算 16 位有符号补码并覆盖写入 TRGLVL_ADDR (0x0044)。
            const bool needLegacyNegTrgFix =
                (m_fn.Debug_WriteReg32 != nullptr && m_fn.ReadRaw16ByEndAddr == nullptr);
            if (needLegacyNegTrgFix && cfg.trgCh < 4u) {
                ensureCalibration(clock, m_lastRangeIdx[cfg.trgCh], m_lastLowImp[cfg.trgCh]);
            }
            for (uint16_t ch = 0; ch < 4u; ++ch) {
                const bool active = (cfg.trgCh == ch);
                const double lvlV = active ? double(cfg.trgLevelUv) / 1e6 : 0.0;
                if (m_fn.SetChTrg(m_handle, ch, active ? cfg.trgEdge : 0u, lvlV) != 0)
                    return FRAME_STATUS_IO_ERROR;
                if (active && needLegacyNegTrgFix) {
                    const uint16_t clkIdx = PcieDriverUtil::wd7104ClockBaseIndex(clock);
                    const uint16_t rIdx = m_lastRangeIdx[ch];
                    const uint8_t impIdx = m_lastLowImp[ch] ? 1u : 0u;
                    if (rIdx < PcieDriverUtil::kWd7104RangeCount) {
                        uint32_t regVal = 0u;
                        const double fullV = double(kWd7104Ranges[rIdx].full_scale_uv) / 1e6;
                        if (PcieDriverUtil::wd7104ComputeLegacyNegTrgReg(
                                cfg.trgEdge, lvlV, fullV,
                                m_cal.gainPos[clkIdx][rIdx][impIdx][ch],
                                m_cal.gainNeg[clkIdx][rIdx][impIdx][ch],
                                m_cal.zero[clkIdx][rIdx][impIdx][ch],
                                regVal)) {
                            if (m_fn.Debug_WriteReg32(m_handle, PcieDriverUtil::kWd7104RegTrgLvl, regVal) != 0)
                                return FRAME_STATUS_IO_ERROR;
                        }
                    }
                }
            }
            if (m_fn.SetTrgMode(m_handle, 3u) != 0)
                return FRAME_STATUS_IO_ERROR;
        }
        return FRAME_STATUS_OK;
    }

    int arm(const LocalAcqConfig &cfg) override
    {
        if (!m_connected || !checkBarAlive()) return FRAME_STATUS_IO_ERROR;
        if (cfg.acqMode == 0) {
            return m_fn.EnTrg(m_handle) == 0 ? FRAME_STATUS_OK : FRAME_STATUS_IO_ERROR;
        }
        if (m_fn.FIFO_Clear_AllCh(m_handle) != 0 || m_fn.ImmSample(m_handle) != 0)
            return FRAME_STATUS_IO_ERROR;
        return FRAME_STATUS_OK;
    }

    int pollFiniteStatus(uint8_t &statusOut) override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        ViUInt8 st = 0;
        if (m_fn.GetSampleStatus(m_handle, &st) != 0) return FRAME_STATUS_IO_ERROR;
        statusOut = st;
        return FRAME_STATUS_OK;
    }

    int softTrigger() override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        const ViStatus rc = m_fn.SoftTrgNow ? m_fn.SoftTrgNow(m_handle) : m_fn.SoftTrgIt(m_handle);
        return rc == 0 ? FRAME_STATUS_OK : FRAME_STATUS_IO_ERROR;
    }

    int readFinitePlanar(const LocalAcqConfig &cfg, std::vector<int16_t> &planarOut,
                         uint32_t &pointsPerChOut) override
    {
        if (!m_connected || !checkBarAlive()) return FRAME_STATUS_IO_ERROR;
        const uint32_t mask = cfg.channelMask & 0x0Fu;
        const uint32_t chCount = popcount32(mask);
        const uint32_t count = cfg.sampleLenUnits * FRAME_CAPTURE_UNIT_POINTS;
        if (!chCount || !count) return FRAME_STATUS_BAD_PARAM;

        planarOut.resize(size_t(chCount) * count);
        if (m_fn.ReadRaw16ByEndAddr) {
            ViUInt32 endAddr = 0;
            if (m_fn.GetSampleAddr(m_handle, 0, &endAddr) != 0) return FRAME_STATUS_IO_ERROR;
            uint32_t slot = 0;
            for (uint16_t ch = 0; ch < 4u; ++ch) {
                if (!(mask & (1u << ch))) continue;
                if (m_fn.ReadRaw16ByEndAddr(m_handle, ch, count, endAddr,
                                            planarOut.data() + size_t(slot) * count) != 0)
                    return FRAME_STATUS_IO_ERROR;
                ++slot;
            }
            pointsPerChOut = count;
            return FRAME_STATUS_OK;
        }

        if (m_fn.ReadVoltageByEndAddr) {
            ViUInt32 endAddr = 0;
            if (m_fn.GetSampleAddr(m_handle, 0, &endAddr) != 0) return FRAME_STATUS_IO_ERROR;
            std::vector<ViReal64> chVolts(count);
            uint32_t slot = 0;
            for (uint16_t ch = 0; ch < 4u; ++ch) {
                if (!(mask & (1u << ch))) continue;
                if (m_fn.ReadVoltageByEndAddr(m_handle, ch, count, endAddr, chVolts.data()) != 0)
                    return FRAME_STATUS_IO_ERROR;
                const auto *desc = findRange(cfg.rangeCode[ch]);
                const double fullV = desc ? (double(desc->full_scale_uv) / 1e6) : 12.3938;
                int16_t *dst = planarOut.data() + size_t(slot) * count;
                for (uint32_t i = 0; i < count; ++i) dst[i] = voltageToRaw16(chVolts[i], fullV);
                ++slot;
            }
            pointsPerChOut = count;
            return FRAME_STATUS_OK;
        }

        // 通用跨平台回退（Windows V1.01 WDOSC.dll 与原厂 libWDOSC.so）
        ViUInt8 chEn[4] = {
            uint8_t((mask & 1u) != 0u),
            uint8_t((mask & 2u) != 0u),
            uint8_t((mask & 4u) != 0u),
            uint8_t((mask & 8u) != 0u)
        };
        std::vector<ViReal64> volts(size_t(chCount) * count);
        ViUInt32 rxCount = 0;
        if (m_fn.ReadVoltage_ALLCh(m_handle, chEn, count, volts.data(), &rxCount) != 0 || rxCount == 0u)
            return FRAME_STATUS_IO_ERROR;
        const uint32_t got = std::min(count, uint32_t(rxCount));
        planarOut.resize(size_t(chCount) * got);
        uint32_t slot = 0;
        for (uint16_t ch = 0; ch < 4u; ++ch) {
            if (!(mask & (1u << ch))) continue;
            const auto *desc = findRange(cfg.rangeCode[ch]);
            const double fullV = desc ? (double(desc->full_scale_uv) / 1e6) : 12.3938;
            const ViReal64 *src = volts.data() + size_t(slot) * rxCount;
            int16_t *dst = planarOut.data() + size_t(slot) * got;
            for (uint32_t i = 0; i < got; ++i) dst[i] = voltageToRaw16(src[i], fullV);
            ++slot;
        }
        pointsPerChOut = got;
        return FRAME_STATUS_OK;
    }

    int readContinuousFifoPlanar(const LocalAcqConfig &cfg, uint32_t maxPoints,
                                 std::vector<int16_t> &planarOut, uint32_t &pointsPerChOut,
                                 uint32_t &fifoAvailOut, uint32_t &fifoCapOut) override
    {
        pointsPerChOut = 0;
        fifoAvailOut = 0;
        fifoCapOut = 64u * 1024u * 1024u;
        if (!m_connected || !checkBarAlive()) return FRAME_STATUS_IO_ERROR;

        const uint32_t mask = cfg.channelMask & 0x0Fu;
        const uint32_t chCount = popcount32(mask);
        if (!chCount || !maxPoints) return FRAME_STATUS_BAD_PARAM;

        ViUInt32 avail = 0;
        if (m_fn.FIFO_Count_AllCh(m_handle, &avail) != 0) return FRAME_STATUS_IO_ERROR;
        if (avail == 0x03FFFFFFu) return FRAME_STATUS_IO_ERROR; // BAR0 0xFFFFFFFF 特征
        fifoAvailOut = avail;
        if (avail == 0u) return FRAME_STATUS_OK;

        const uint32_t req = std::min<uint32_t>(avail, maxPoints);
        ViUInt8 chEn[4] = {
            uint8_t((mask & 1u) != 0u),
            uint8_t((mask & 2u) != 0u),
            uint8_t((mask & 4u) != 0u),
            uint8_t((mask & 8u) != 0u)
        };
        planarOut.resize(size_t(chCount) * req);
        ViUInt32 rx = 0;
        if (m_fn.FIFO_ReadRaw16Direct) {
            if (m_fn.FIFO_ReadRaw16Direct(m_handle, chEn, req, planarOut.data(), &rx) != 0)
                return FRAME_STATUS_IO_ERROR;
            pointsPerChOut = rx;
            return FRAME_STATUS_OK;
        }

        const bool contiguousFromCh0 = (mask != 0u) && (((mask + 1u) & mask) == 0u);
        if (contiguousFromCh0) {
            if (m_fn.FIFO_ReadVoltage_ALLCh16(m_handle, chEn, req, planarOut.data(), &rx) != 0)
                return FRAME_STATUS_IO_ERROR;
            pointsPerChOut = rx;
            return FRAME_STATUS_OK;
        }

        // 稀疏通道掩码回退：原厂 FIFO_Count_AllCh 依赖 CH0 读指针，强制一并读取 CH0 后打包启用通道
        std::vector<ViInt16> allBuf(size_t(4u) * req);
        ViUInt8 readEn[4] = {1u, chEn[1], chEn[2], chEn[3]};
        if (m_fn.FIFO_ReadVoltage_ALLCh16(m_handle, readEn, req, allBuf.data(), &rx) != 0)
            return FRAME_STATUS_IO_ERROR;
        const uint32_t got = std::min<uint32_t>(req, uint32_t(rx));
        planarOut.resize(size_t(chCount) * got);
        uint32_t dstSlot = 0;
        uint32_t srcSlot = 0;
        for (uint32_t ch = 0; ch < 4u; ++ch) {
            if (!readEn[ch]) continue;
            if (chEn[ch]) {
                std::memcpy(planarOut.data() + size_t(dstSlot) * got,
                            allBuf.data() + size_t(srcSlot) * rx,
                            size_t(got) * sizeof(int16_t));
                ++dstSlot;
            }
            ++srcSlot;
        }
        pointsPerChOut = got;
        return FRAME_STATUS_OK;
    }

    void stop() override
    {
        if (m_connected && m_fn.StopSample) (void)m_fn.StopSample(m_handle);
    }

    void park() override
    {
        if (!m_connected) return;
        stop();
        if (m_fn.SetInputResisEn) {
            for (uint16_t ch = 0; ch < 4u; ++ch) (void)m_fn.SetInputResisEn(m_handle, ch, 0);
        }
    }

    void close() override
    {
        if (m_connected) {
            park();
            if (m_fn.Close) (void)m_fn.Close(m_handle);
            m_connected = false;
        }
        if (m_lib.isLoaded()) m_lib.unload();
    }

private:
    void loadGlobalCalibration()
    {
        if (m_fn.ReadZero_SYS) {
            double sysVals[4]{};
            if (m_fn.ReadZero_SYS(m_handle, sysVals) == 0) {
                for (uint32_t ch = 0; ch < 4u; ++ch) {
                    if (std::isfinite(sysVals[ch])) m_cal.zeroSys[ch] = sysVals[ch];
                }
                m_cal.zeroSysValid = true;
            }
        }
        if (m_fn.ReadZero_G) {
            double rg[9][4]{};
            if (m_fn.ReadZero_G(m_handle, rg) == 0) {
                for (uint16_t r = 0; r < 9u; ++r) {
                    for (uint32_t ch = 0; ch < 4u; ++ch) {
                        const double v = rg[r][ch];
                        if (std::isfinite(v) && std::fabs(v) >= 0.05 && std::fabs(v) <= 50.0) {
                            m_cal.rangGain[r][ch] = v;
                        }
                    }
                }
                m_cal.rangGainValid = true;
            }
        }
    }

    void ensureCalibration(uint16_t clk, uint16_t rangeIdx, uint8_t lowImp)
    {
        const uint16_t clkIdx = PcieDriverUtil::wd7104ClockBaseIndex(clk);
        const uint8_t impIdx = lowImp ? 1u : 0u;
        if (rangeIdx >= PcieDriverUtil::kWd7104RangeCount || m_cal.valid[clkIdx][rangeIdx][impIdx])
            return;

        for (uint32_t ch = 0; ch < 4u; ++ch) {
            m_cal.zero[clkIdx][rangeIdx][impIdx][ch] = 0.0;
            m_cal.gainPos[clkIdx][rangeIdx][impIdx][ch] = 1.0;
            m_cal.gainNeg[clkIdx][rangeIdx][impIdx][ch] = 1.0;
        }
        if (!(rangeIdx < 4u && impIdx)) {
            double vals[4]{};
            if (m_fn.ReadZero && m_fn.ReadZero(m_handle, rangeIdx, clkIdx, impIdx, vals) == 0) {
                for (uint32_t ch = 0; ch < 4u; ++ch) {
                    if (std::isfinite(vals[ch])) m_cal.zero[clkIdx][rangeIdx][impIdx][ch] = vals[ch];
                }
            }
            if (m_fn.ReadGain) {
                if (m_fn.ReadGain(m_handle, rangeIdx, 0u, clkIdx, impIdx, vals) == 0) {
                    for (uint32_t ch = 0; ch < 4u; ++ch) {
                        if (std::isfinite(vals[ch]) && std::fabs(vals[ch]) >= 1e-6)
                            m_cal.gainPos[clkIdx][rangeIdx][impIdx][ch] = vals[ch];
                    }
                }
                if (m_fn.ReadGain(m_handle, rangeIdx, 1u, clkIdx, impIdx, vals) == 0) {
                    for (uint32_t ch = 0; ch < 4u; ++ch) {
                        if (std::isfinite(vals[ch]) && std::fabs(vals[ch]) >= 1e-6)
                            m_cal.gainNeg[clkIdx][rangeIdx][impIdx][ch] = vals[ch];
                    }
                }
            }
        }
        m_cal.valid[clkIdx][rangeIdx][impIdx] = 1u;
    }

    bool checkBarAlive() const
    {
        if (!m_fn.Debug_ReadReg32) return true;
        ViUInt32 r0 = 0, r30 = 0;
        if (m_fn.Debug_ReadReg32(m_handle, 0x00u, &r0) == 0 &&
            m_fn.Debug_ReadReg32(m_handle, 0x30u, &r30) == 0 &&
            r0 == 0xFFFFFFFFu && r30 == 0xFFFFFFFFu) {
            return false;
        }
        return true;
    }

    struct FnTable {
        ViStatus (WD_API_CALL *AutoConnectToFirst)(ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *Close)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *StopSample)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *SoftTrgIt)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *SoftTrgNow)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *GetSampleStatus)(ViUInt32, ViUInt8 *) = nullptr;
        ViStatus (WD_API_CALL *SetTrgMode)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *GetSampleAddr)(ViUInt32, ViUInt16, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *SetInputResisEn)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetACDC)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetRange)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetSampleClk)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *ADCCLK_DIV)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetSampleLength)(ViUInt32, ViUInt32, ViInt32) = nullptr;
        ViStatus (WD_API_CALL *SetSampleModule)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetChEnable)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetZeroTOHW)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *SetPlusWidth)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetChTrg)(ViUInt32, ViUInt16, ViUInt16, ViReal64) = nullptr;
        ViStatus (WD_API_CALL *EnTrg)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *ImmSample)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *FIFO_Clear_AllCh)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *FIFO_Count_AllCh)(ViUInt32, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *FIFO_ReadVoltage_ALLCh16)(ViUInt32, ViUInt8[4], ViUInt32, ViInt16 *, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *ReadVoltage_ALLCh)(ViUInt32, ViUInt8[4], ViUInt32, ViReal64 *, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *ReadVoltageByEndAddr)(ViUInt32, ViUInt16, ViUInt32, ViUInt32, ViReal64 *) = nullptr;
        ViStatus (WD_API_CALL *ReadRaw16ByEndAddr)(ViUInt32, ViUInt16, ViUInt32, ViUInt32, ViInt16 *) = nullptr;
        ViStatus (WD_API_CALL *FIFO_ReadRaw16Direct)(ViUInt32, ViUInt8[4], ViUInt32, ViInt16 *, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *Debug_ReadReg32)(ViUInt32, ViUInt32, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *Debug_WriteReg32)(ViUInt32, ViUInt32, ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *ReadZero)(ViUInt32, ViUInt16, ViUInt16, ViUInt16, double *) = nullptr;
        ViStatus (WD_API_CALL *ReadGain)(ViUInt32, ViUInt16, ViUInt16, ViUInt16, ViUInt16, double[]) = nullptr;
        ViStatus (WD_API_CALL *ReadZero_SYS)(ViUInt32, double *) = nullptr;
        ViStatus (WD_API_CALL *ReadZero_G)(ViUInt32, double[9][4]) = nullptr;
    } m_fn{};

    QLibrary m_lib;
    QString m_libPath;
    ViUInt32 m_handle = 0;
    bool m_connected = false;
    uint16_t m_lastClock = 0;
    uint16_t m_lastRangeIdx[4]{2u, 2u, 2u, 2u};
    uint8_t m_lastLowImp[4]{};
    PcieDriverUtil::Wd7104CalTable m_cal;
};

// ============================================================================
// 低速 32 路 PCIe 采集卡驱动适配（WDDAQ2.dll / libWDDAQ2.so）
// ============================================================================
class Wd6522LocalDriver final : public ILocalBoardDriver
{
public:
    ~Wd6522LocalDriver() override { close(); }

    bool open(QString *diagOut)
    {
        const QStringList candidates = candidateLibraryPaths(
            "WD6522_LIB_PATH", QStringLiteral("WDDAQ2"), QStringLiteral("libWDDAQ2.so"));
        QString lastErr;
        for (const QString &path : candidates) {
            m_lib.setFileName(path);
            if (m_lib.load()) {
                m_libPath = m_lib.fileName();
                break;
            }
            lastErr = m_lib.errorString();
        }
        if (!m_lib.isLoaded()) {
            if (diagOut) *diagOut = QStringLiteral("低速 32 路驱动未加载（%1）").arg(lastErr);
            return false;
        }

        auto loadReq = [this](auto &fn, const char *sym) -> bool {
            fn = reinterpret_cast<typename std::remove_reference<decltype(fn)>::type>(m_lib.resolve(sym));
            return fn != nullptr;
        };
        auto loadOpt = [this](auto &fn, const char *sym) {
            fn = reinterpret_cast<typename std::remove_reference<decltype(fn)>::type>(m_lib.resolve(sym));
        };

        const bool ok =
            loadReq(m_fn.AutoConnectToFirst, "WDDAQ2_AutoConnectToFirst") &&
            loadReq(m_fn.Close, "WDDAQ2_Close") &&
            loadReq(m_fn.GetCardInfo, "WDDAQ2_GetCardInfo") &&
            loadReq(m_fn.StopSample, "WDDAQ2_StopSample") &&
            loadReq(m_fn.SoftTrgIt, "WDDAQ2_SoftTrgIt") &&
            loadReq(m_fn.GetSampleStatus, "WDDAQ2_GetSampleStatus") &&
            loadReq(m_fn.SetTrgMode, "WDDAQ2_SetTrgMode") &&
            loadReq(m_fn.SetRange, "WDDAQ2_SetRange") &&
            loadReq(m_fn.SetSampleClk, "WDDAQ2_SetSampleClk") &&
            loadReq(m_fn.SetSampleLength, "WDDAQ2_SetSampleLength") &&
            loadReq(m_fn.SetSampleModule, "WDDAQ2_SetSampleModule") &&
            loadReq(m_fn.SetPlusWidth, "WDDAQ2_SetPlusWidth") &&
            loadReq(m_fn.SetChTrg, "WDDAQ2_SetChTrg") &&
            loadReq(m_fn.EnTrg, "WDDAQ2_EnTrg") &&
            loadReq(m_fn.ImmSample, "WDDAQ2_ImmSample") &&
            loadReq(m_fn.FIFO_Clear_AllCh, "WDDAQ2_FIFO_Clear_AllCh") &&
            loadReq(m_fn.FIFO_Count_AllCh, "WDDAQ2_FIFO_Count_AllCh") &&
            loadReq(m_fn.FIFO_ReadVoltage_ALLCh16, "WDDAQ2_FIFO_ReadVoltage_ALLCh16") &&
            loadReq(m_fn.ReadVoltage_ALLCh, "WDDAQ2_ReadVoltage_ALLCh");

        if (!ok) {
            if (diagOut) *diagOut = QStringLiteral("低速 32 路驱动缺少必需导出符号（%1）").arg(m_libPath);
            m_lib.unload();
            return false;
        }
        loadOpt(m_fn.SetACDC, "WDDAQ2_SetACDC");
        loadOpt(m_fn.SetChEnable, "WDDAQ2_SetChEnable");
        loadOpt(m_fn.InitRawStream, "WDDAQ2_InitRawStream");
        loadOpt(m_fn.ReadStreamRaw16, "WDDAQ2_ReadStreamRaw16");
        loadOpt(m_fn.ReadCaptureRaw16, "WDDAQ2_ReadCaptureRaw16");

        if (m_fn.AutoConnectToFirst(&m_handle) != 0) {
            if (diagOut) *diagOut = QStringLiteral("未发现低速 32 路 PCIe 板卡");
            m_lib.unload();
            return false;
        }
        std::memset(&m_info, 0, sizeof(m_info));
        if (m_fn.GetCardInfo(m_handle, &m_info) != 0 || m_info.ADChCount == 0u ||
            m_info.ADChCount > WD6522_CHANNEL_COUNT) {
            m_fn.Close(m_handle);
            m_lib.unload();
            if (diagOut) *diagOut = QStringLiteral("读取低速 32 路板卡信息失败");
            return false;
        }
        m_connected = true;
        if (diagOut) {
            *diagOut = QStringLiteral("已连接低速 %1 路 PCIe 板卡（%2）")
                .arg(m_info.ADChCount).arg(m_libPath);
        }
        return true;
    }

    uint16_t boardId() const override { return FRAME_BOARD_ID_WD6522; }
    uint8_t cardRange() const override { return uint8_t(m_info.CardRange); }
    QString boardModelName() const override { return QStringLiteral("WD6522"); }
    QString driverLibraryPath() const override { return m_libPath; }

    static uint16_t rangeBitForCode(uint16_t cardRange, uint8_t code)
    {
        if (cardRange == 0u) {
            static const uint16_t kBits[7] = {0u, 1u << 5, 1u << 4, 1u << 3, 1u << 2, 1u << 1, 1u << 0};
            return code <= 6u ? kBits[code] : 0u;
        }
        static const uint16_t kBits[9] = {0u, 0u, 0u, 1u << 5, 1u << 4, 1u << 3, 1u << 2, 1u << 1, 1u << 0};
        return code <= 8u ? kBits[code] : 0u;
    }

    static uint32_t clockMaskToHz(uint16_t mask)
    {
        switch (mask) {
        case kDaq2Clk1000KHz: return 1000000u;
        case kDaq2Clk500KHz:  return 500000u;
        case kDaq2Clk250KHz:  return 250000u;
        case kDaq2Clk100KHz:  return 100000u;
        case kDaq2Clk50KHz:   return 50000u;
        case kDaq2Clk25KHz:   return 25000u;
        case kDaq2Clk10KHz:   return 10000u;
        case kDaq2Clk5KHz:    return 5000u;
        default:              return 0u;
        }
    }

    uint16_t rateToClockMask(uint32_t rateHz) const
    {
        for (unsigned bit = 0; bit < 8u; ++bit) {
            const uint16_t m = uint16_t(1u << bit);
            if ((m_info.ClkMask & m) && clockMaskToHz(m) == rateHz) return m;
        }
        return 0u;
    }

    board_range_desc_t rangeDesc(uint8_t code) const
    {
        static const uint32_t kNom[9]    = {0, 312500, 625000, 1250000, 2500000, 5000000, 10000000, 20000000, 40000000};
        static const uint32_t kFull10[9] = {0, 375000, 750000, 1500000, 3000000, 6000000, 12000000,        0,        0};
        static const uint32_t kFull40[9] = {0,      0,      0, 1459000, 2918000, 5835000, 11670000, 23341000, 46683000};
        if (code > 8u) return board_range_desc_t{};
        return board_range_desc_t{code, 0, 0, kNom[code], m_info.CardRange ? kFull40[code] : kFull10[code]};
    }

    void fillCaps(board_caps_t &caps) const override
    {
        std::memset(&caps, 0, sizeof(caps));
        caps.board_id = FRAME_BOARD_ID_WD6522;
        caps.card_range = uint8_t(m_info.CardRange);
        caps.analog_channels = uint8_t(m_info.ADChCount);
        caps.cap_flags = (m_info.CapaMask & kDaq2CapCoupling) ? FRAME_BOARD_CAP_ACDC_COUPLING : 0u;
        caps.max_sample_len_k = m_info.ChFIFOMaxSize ? m_info.ChFIFOMaxSize : 4096u;
        for (unsigned bit = 0; bit < 8u; ++bit) {
            const uint16_t m = uint16_t(1u << bit);
            if (m_info.ClkMask & m) caps.rates_hz[caps.rate_count++] = clockMaskToHz(m);
        }
        for (uint8_t code = 1u; code <= 8u; ++code) {
            if (m_info.RangeMask & rangeBitForCode(m_info.CardRange, code)) {
                caps.ranges[caps.range_count++] = rangeDesc(code);
            }
        }
    }

    double channelNominalV(uint8_t rangeCode) const override
    {
        return double(rangeDesc(rangeCode).nominal_uv) / 1e6;
    }

    double channelScaleVPerLsb(uint32_t, uint8_t rangeCode) const override
    {
        const uint32_t fullUv = rangeDesc(rangeCode).full_scale_uv;
        return fullUv ? (double(fullUv) / (1e6 * 32768.0)) : (12.0 / 32768.0);
    }

    bool isRateSupported(uint32_t rateHz) const override { return rateToClockMask(rateHz) != 0u; }

    int validateFrontend(uint32_t, const uint8_t *,
                         uint32_t acMask, uint32_t gndMask, uint32_t imp50OhmMask) const override
    {
        if (acMask & gndMask) return FRAME_STATUS_BAD_PARAM;
        if (gndMask || imp50OhmMask) return FRAME_STATUS_UNSUPPORTED;
        if (acMask && !(m_info.CapaMask & kDaq2CapCoupling)) return FRAME_STATUS_UNSUPPORTED;
        return FRAME_STATUS_OK;
    }

    int configure(const LocalAcqConfig &cfg, bool force) override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        const uint16_t clkMask = rateToClockMask(cfg.sampleRateHz);
        if (!clkMask) return FRAME_STATUS_UNSUPPORTED;
        if (m_fn.StopSample(m_handle) != 0) return FRAME_STATUS_IO_ERROR;

        for (uint16_t ch = 0; ch < m_info.ADChCount; ++ch) {
            if (!(cfg.channelMask & (1u << ch))) continue;
            const uint16_t rBit = rangeBitForCode(m_info.CardRange, cfg.rangeCode[ch]);
            if (!rBit || m_fn.SetRange(m_handle, ch, rBit) != 0) return FRAME_STATUS_IO_ERROR;
            if ((m_info.CapaMask & kDaq2CapCoupling) && m_fn.SetACDC) {
                const uint16_t ac = uint16_t((cfg.acMask >> ch) & 1u);
                if (m_fn.SetACDC(m_handle, ch, ac) != 0) return FRAME_STATUS_IO_ERROR;
            }
        }

        if (m_fn.SetSampleClk(m_handle, clkMask) != 0) return FRAME_STATUS_IO_ERROR;
        if (cfg.acqMode == 0 && m_fn.SetSampleLength(m_handle, cfg.sampleLenUnits, cfg.postTrgUnits) != 0)
            return FRAME_STATUS_IO_ERROR;
        // WD6522: 0 = 定长触发采集, 1 = 连续 FIFO 采集
        if (m_fn.SetSampleModule(m_handle, cfg.acqMode) != 0) return FRAME_STATUS_IO_ERROR;
        if (m_fn.SetTrgMode(m_handle, 0) != 0) return FRAME_STATUS_IO_ERROR;

        if (cfg.acqMode == 0 && cfg.trgMode != 0 && !force) {
            if (cfg.trgEdge == FRAME_TRIG_EDGE_NEG_PULSE || cfg.trgEdge == FRAME_TRIG_EDGE_POS_PULSE) {
                const uint16_t bot = std::max<uint16_t>(1u, cfg.pulseBot01Us);
                const uint16_t top = std::max<uint16_t>(bot, cfg.pulseTop01Us);
                if (m_fn.SetPlusWidth(m_handle, bot, top) != 0) return FRAME_STATUS_IO_ERROR;
            }
            for (uint16_t ch = 0; ch < m_info.ADChCount; ++ch) {
                const bool active = (cfg.trgCh == ch);
                const double lvlV = active ? double(cfg.trgLevelUv) / 1e6 : 0.0;
                if (m_fn.SetChTrg(m_handle, ch, active ? cfg.trgEdge : 0u, lvlV) != 0)
                    return FRAME_STATUS_IO_ERROR;
            }
            if (m_fn.SetTrgMode(m_handle, 3u) != 0) return FRAME_STATUS_IO_ERROR;
        }
        return FRAME_STATUS_OK;
    }

    int arm(const LocalAcqConfig &cfg) override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        if (cfg.acqMode == 0) {
            return m_fn.EnTrg(m_handle) == 0 ? FRAME_STATUS_OK : FRAME_STATUS_IO_ERROR;
        }
        if (m_fn.InitRawStream && m_fn.ReadStreamRaw16) {
            std::memset(&m_rawStream, 0, sizeof(m_rawStream));
            if (m_fn.InitRawStream(&m_rawStream, cfg.channelMask, cfg.sampleRateHz) != 0)
                return FRAME_STATUS_IO_ERROR;
            m_rawStreamActive = true;
            return m_fn.ImmSample(m_handle) == 0 ? FRAME_STATUS_OK : FRAME_STATUS_IO_ERROR;
        }
        m_rawStreamActive = false;
        if (m_fn.FIFO_Clear_AllCh(m_handle) != 0 || m_fn.ImmSample(m_handle) != 0)
            return FRAME_STATUS_IO_ERROR;
        return FRAME_STATUS_OK;
    }

    int pollFiniteStatus(uint8_t &statusOut) override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        ViUInt8 st = 0;
        if (m_fn.GetSampleStatus(m_handle, &st) != 0) return FRAME_STATUS_IO_ERROR;
        statusOut = st;
        return FRAME_STATUS_OK;
    }

    int softTrigger() override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        return m_fn.SoftTrgIt(m_handle) == 0 ? FRAME_STATUS_OK : FRAME_STATUS_IO_ERROR;
    }

    int readFinitePlanar(const LocalAcqConfig &cfg, std::vector<int16_t> &planarOut,
                         uint32_t &pointsPerChOut) override
    {
        if (!m_connected) return FRAME_STATUS_IO_ERROR;
        const uint32_t mask = cfg.channelMask;
        const uint32_t chCount = popcount32(mask);
        const uint32_t count = cfg.sampleLenUnits * FRAME_CAPTURE_UNIT_POINTS;
        if (!chCount || !count) return FRAME_STATUS_BAD_PARAM;

        // Linux patched libWDDAQ2.so 零拷贝直读路径（避免 int16 -> double -> int16 往返）
        if (m_fn.ReadCaptureRaw16) {
            planarOut.resize(size_t(chCount) * count);
            Daq2RawBlockCompat block{};
            const ViStatus rc = m_fn.ReadCaptureRaw16(
                m_handle, mask, 0u, count,
                reinterpret_cast<ViUInt16 *>(planarOut.data()),
                ViUInt32(planarOut.size()), &block);
            if (rc != 0 || block.points_per_channel == 0u) return FRAME_STATUS_IO_ERROR;
            const uint32_t got = std::min(count, uint32_t(block.points_per_channel));
            if (got < count) {
                std::vector<int16_t> trimmed(size_t(chCount) * got);
                for (uint32_t s = 0; s < chCount; ++s) {
                    std::memcpy(trimmed.data() + size_t(s) * got,
                                planarOut.data() + size_t(s) * block.points_per_channel,
                                size_t(got) * sizeof(int16_t));
                }
                planarOut.swap(trimmed);
            }
            pointsPerChOut = got;
            return FRAME_STATUS_OK;
        }

        ViUInt8 chEn[WD6522_CHANNEL_COUNT]{};
        for (uint32_t ch = 0; ch < m_info.ADChCount; ++ch)
            chEn[ch] = uint8_t((mask & (1u << ch)) != 0u);

        std::vector<ViReal64> volts(size_t(chCount) * count);
        ViUInt32 rxCount = 0;
        if (m_fn.ReadVoltage_ALLCh(m_handle, chEn, count, volts.data(), &rxCount) != 0 || rxCount == 0u)
            return FRAME_STATUS_IO_ERROR;

        const uint32_t got = std::min(count, uint32_t(rxCount));
        planarOut.resize(size_t(chCount) * got);
        uint32_t slot = 0;
        for (uint32_t ch = 0; ch < m_info.ADChCount; ++ch) {
            if (!(mask & (1u << ch))) continue;
            const double fullV = double(rangeDesc(cfg.rangeCode[ch]).full_scale_uv) / 1e6;
            const ViReal64 *src = volts.data() + size_t(slot) * rxCount;
            int16_t *dst = planarOut.data() + size_t(slot) * got;
            for (uint32_t i = 0; i < got; ++i) dst[i] = voltageToRaw16(src[i], fullV > 0.0 ? fullV : 12.0);
            ++slot;
        }
        pointsPerChOut = got;
        return FRAME_STATUS_OK;
    }

    int readContinuousFifoPlanar(const LocalAcqConfig &cfg, uint32_t maxPoints,
                                 std::vector<int16_t> &planarOut, uint32_t &pointsPerChOut,
                                 uint32_t &fifoAvailOut, uint32_t &fifoCapOut) override
    {
        pointsPerChOut = 0;
        fifoAvailOut = 0;
        fifoCapOut = uint32_t(m_info.ChFIFOMaxSize ? m_info.ChFIFOMaxSize : 4096u) * 1024u;
        if (!m_connected) return FRAME_STATUS_IO_ERROR;

        const uint32_t mask = cfg.channelMask;
        const uint32_t chCount = popcount32(mask);
        if (!chCount || !maxPoints) return FRAME_STATUS_BAD_PARAM;

        // Linux patched libWDDAQ2.so 零拷贝连续流直读路径
        if (m_rawStreamActive && m_fn.ReadStreamRaw16) {
            planarOut.resize(size_t(chCount) * maxPoints);
            Daq2RawBlockCompat block{};
            const ViStatus rc = m_fn.ReadStreamRaw16(
                m_handle, &m_rawStream, maxPoints,
                reinterpret_cast<ViUInt16 *>(planarOut.data()),
                ViUInt32(planarOut.size()), &block);
            if (rc != 0) return FRAME_STATUS_IO_ERROR;
            const uint32_t got = std::min<uint32_t>(maxPoints, uint32_t(block.points_per_channel));
            const uint64_t readEnd = block.first_point + block.points_per_channel;
            const uint64_t unread = (block.total_points > readEnd) ? (block.total_points - readEnd) : 0ull;
            fifoAvailOut = (unread > 0xFFFFFFFFull) ? 0xFFFFFFFFu : uint32_t(unread);
            pointsPerChOut = got;
            if (got == 0u) {
                planarOut.clear();
            } else if (got < maxPoints) {
                planarOut.resize(size_t(chCount) * got);
            }
            return FRAME_STATUS_OK;
        }

        ViUInt32 avail = 0;
        if (m_fn.FIFO_Count_AllCh(m_handle, &avail) != 0) return FRAME_STATUS_IO_ERROR;
        fifoAvailOut = avail;
        if (avail == 0u) return FRAME_STATUS_OK;

        const uint32_t req = std::min<uint32_t>(avail, maxPoints);
        ViUInt8 chEn[WD6522_CHANNEL_COUNT]{};
        for (uint32_t ch = 0; ch < m_info.ADChCount; ++ch)
            chEn[ch] = uint8_t((mask & (1u << ch)) != 0u);

        planarOut.resize(size_t(chCount) * req);
        ViUInt32 rx = 0;
        if (m_fn.FIFO_ReadVoltage_ALLCh16(m_handle, chEn, req, planarOut.data(), &rx) != 0)
            return FRAME_STATUS_IO_ERROR;
        pointsPerChOut = rx;
        return FRAME_STATUS_OK;
    }

    void stop() override
    {
        m_rawStreamActive = false;
        if (m_connected && m_fn.StopSample) (void)m_fn.StopSample(m_handle);
    }

    void park() override { stop(); }

    void close() override
    {
        if (m_connected) {
            stop();
            if (m_fn.Close) (void)m_fn.Close(m_handle);
            m_connected = false;
        }
        if (m_lib.isLoaded()) m_lib.unload();
    }

private:
    struct FnTable {
        ViStatus (WD_API_CALL *AutoConnectToFirst)(ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *Close)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *GetCardInfo)(ViUInt32, Daq2DeviceInfoRaw *) = nullptr;
        ViStatus (WD_API_CALL *StopSample)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *SoftTrgIt)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *GetSampleStatus)(ViUInt32, ViUInt8 *) = nullptr;
        ViStatus (WD_API_CALL *SetTrgMode)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetACDC)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetChEnable)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetRange)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetSampleClk)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetSampleLength)(ViUInt32, ViUInt32, ViInt32) = nullptr;
        ViStatus (WD_API_CALL *SetSampleModule)(ViUInt32, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetPlusWidth)(ViUInt32, ViUInt16, ViUInt16) = nullptr;
        ViStatus (WD_API_CALL *SetChTrg)(ViUInt32, ViUInt16, ViUInt16, ViReal64) = nullptr;
        ViStatus (WD_API_CALL *EnTrg)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *ImmSample)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *FIFO_Clear_AllCh)(ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *FIFO_Count_AllCh)(ViUInt32, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *FIFO_ReadVoltage_ALLCh16)(ViUInt32, ViUInt8[WD6522_CHANNEL_COUNT], ViUInt32, ViInt16 *, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *ReadVoltage_ALLCh)(ViUInt32, ViUInt8[WD6522_CHANNEL_COUNT], ViUInt32, ViReal64 *, ViUInt32 *) = nullptr;
        ViStatus (WD_API_CALL *InitRawStream)(Daq2RawStreamCompat *, ViUInt32, ViUInt32) = nullptr;
        ViStatus (WD_API_CALL *ReadStreamRaw16)(ViUInt32, Daq2RawStreamCompat *, ViUInt32, ViUInt16 *, ViUInt32, Daq2RawBlockCompat *) = nullptr;
        ViStatus (WD_API_CALL *ReadCaptureRaw16)(ViUInt32, ViUInt32, ViUInt32, ViUInt32, ViUInt16 *, ViUInt32, Daq2RawBlockCompat *) = nullptr;
    } m_fn{};

    QLibrary m_lib;
    QString m_libPath;
    ViUInt32 m_handle = 0;
    Daq2DeviceInfoRaw m_info{};
    Daq2RawStreamCompat m_rawStream{};
    bool m_rawStreamActive = false;
    bool m_connected = false;
};

} // namespace

namespace PcieDriverUtil {

Wd7104CalTable::Wd7104CalTable()
{
    for (uint32_t clk = 0; clk < 2u; ++clk) {
        for (uint32_t r = 0; r < kWd7104RangeCount; ++r) {
            for (uint32_t imp = 0; imp < 2u; ++imp) {
                valid[clk][r][imp] = 0u;
                for (uint32_t ch = 0; ch < kWd7104ChannelCount; ++ch) {
                    zero[clk][r][imp][ch] = 0.0;
                    gainPos[clk][r][imp][ch] = 1.0;
                    gainNeg[clk][r][imp][ch] = 1.0;
                }
            }
        }
    }
    for (uint32_t ch = 0; ch < kWd7104ChannelCount; ++ch) zeroSys[ch] = 0.0;
    for (uint16_t r = 0; r < kWd7104RangeCount; ++r) {
        const double def = wd7104DefaultRangGain(r);
        for (uint32_t ch = 0; ch < kWd7104ChannelCount; ++ch) rangGain[r][ch] = def;
    }
}

uint16_t wd7104ClockBaseIndex(uint16_t sampleClk)
{
    return (sampleClk == 0u) ? 0u : 1u;
}

double wd7104DefaultRangGain(uint16_t rangeIdx)
{
    return (rangeIdx < 4u) ? 10.0 : 1.0;
}

void wd7104DecodeRangGainSector(const uint16_t rawWords[36],
                                double out[kWd7104RangeCount][kWd7104ChannelCount])
{
    bool headBlank = true;
    bool tailBlank = true;
    for (uint32_t i = 0; i < kWd7104RangeCount; ++i) {
        if (rawWords[i] != 0x0000u && rawWords[i] != 0xFFFFu) {
            headBlank = false;
            break;
        }
    }
    for (uint32_t i = kWd7104RangeCount; i < kWd7104RangeCount * kWd7104ChannelCount; ++i) {
        if (rawWords[i] != 0x0000u && rawWords[i] != 0xFFFFu) {
            tailBlank = false;
            break;
        }
    }

    if (headBlank && tailBlank) {
        for (uint16_t r = 0; r < kWd7104RangeCount; ++r) {
            const double def = wd7104DefaultRangGain(r);
            for (uint32_t ch = 0; ch < kWd7104ChannelCount; ++ch) out[r][ch] = def;
        }
        return;
    }

    if (tailBlank) {
        const double scale = (int16_t(rawWords[0]) >= 5000) ? 1000.0 : 200.0;
        for (uint16_t r = 0; r < kWd7104RangeCount; ++r) {
            const uint16_t raw = rawWords[r];
            double v = (raw == 0x0000u || raw == 0xFFFFu)
                ? wd7104DefaultRangGain(r)
                : (double(int16_t(raw)) / scale);
            if (!std::isfinite(v) || std::fabs(v) < 0.05 || std::fabs(v) > 50.0) {
                v = wd7104DefaultRangGain(r);
            }
            for (uint32_t ch = 0; ch < kWd7104ChannelCount; ++ch) out[r][ch] = v;
        }
        return;
    }

    for (uint16_t r = 0; r < kWd7104RangeCount; ++r) {
        for (uint32_t ch = 0; ch < kWd7104ChannelCount; ++ch) {
            const uint16_t raw = rawWords[r * kWd7104ChannelCount + ch];
            double v = (raw == 0x0000u || raw == 0xFFFFu)
                ? wd7104DefaultRangGain(r)
                : (double(int16_t(raw)) / 200.0);
            if (!std::isfinite(v) || std::fabs(v) < 0.05 || std::fabs(v) > 50.0) {
                v = wd7104DefaultRangGain(r);
            }
            out[r][ch] = v;
        }
    }
}

double wd7104Raw16ToVolts(int16_t rawCode, double fullScaleV,
                          double gainPos, double gainNeg, double zeroSysV)
{
    if (!std::isfinite(fullScaleV) || fullScaleV <= 0.0) return 0.0;
    const double rawV = (double(rawCode) / 32768.0) * fullScaleV;
    double g = (rawCode >= 0) ? gainPos : gainNeg;
    if (!std::isfinite(g) || std::fabs(g) < 1e-6) g = 1.0;
    const double z = std::isfinite(zeroSysV) ? zeroSysV : 0.0;
    return rawV * g - z;
}

int16_t wd7104VoltsToRaw16(double volts, double fullScaleV,
                           double gainPos, double gainNeg, double zeroSysV)
{
    if (!std::isfinite(volts) || !std::isfinite(fullScaleV) || fullScaleV <= 1e-9) return 0;
    const double z = std::isfinite(zeroSysV) ? zeroSysV : 0.0;
    const double adj = volts + z;
    double g = (adj >= 0.0) ? gainPos : gainNeg;
    if (!std::isfinite(g) || std::fabs(g) < 1e-6) g = 1.0;
    const double rawV = adj / g;
    const double codeD = (rawV * 32768.0) / fullScaleV;
    if (codeD <= -32768.0) return -32768;
    if (codeD >= 32767.0) return 32767;
    return int16_t(std::lrint(codeD));
}

bool wd7104ComputeLegacyNegTrgReg(uint16_t trgEdge, double levelV, double fullScaleV,
                                  double gainPos, double gainNeg, double zeroV,
                                  uint32_t &regValOut)
{
    if (!std::isfinite(levelV) || !std::isfinite(fullScaleV) || fullScaleV <= 1e-9) return false;
    double g = (levelV > 0.0) ? gainPos : gainNeg;
    if (!std::isfinite(g) || std::fabs(g) < 1e-6) g = 1.0;
    const double z = std::isfinite(zeroV) ? zeroV : 0.0;
    const double adjV = levelV / g + z;
    if (adjV >= 0.0) return false;

    const double raw = (adjV * 32767.0) / fullScaleV;
    int32_t code = 0;
    if (raw <= -32768.0) code = -32768;
    else if (raw >= 32767.0) code = 32767;
    else code = int32_t(std::lrint(raw));

    regValOut = (uint32_t(trgEdge) << 16) | uint32_t(uint16_t(int16_t(code)));
    return true;
}

QStringList candidateDriverLibraryPaths(const QString &envOverride,
                                        const QString &winBaseName,
                                        const QString &linuxLibName,
                                        const QString &appDir,
                                        bool isWindows)
{
    QStringList list;
    if (!envOverride.isEmpty()) list.append(envOverride);

    if (isWindows) {
        if (!appDir.isEmpty()) {
            list.append(QDir(appDir).filePath(winBaseName + QStringLiteral(".dll")));
            list.append(QDir(appDir).filePath(QStringLiteral("drivers/") + winBaseName + QStringLiteral(".dll")));
        }
        list.append(winBaseName);
    } else {
        if (!appDir.isEmpty()) {
            list.append(QDir(appDir).filePath(linuxLibName));
            list.append(QDir(appDir).filePath(QStringLiteral("drivers/") + linuxLibName));
            list.append(QDir(appDir).filePath(QStringLiteral("../lib/") + linuxLibName));
        }
        list.append(QStringLiteral("/usr/local/lib/") + linuxLibName);
        list.append(linuxLibName);
    }
    return list;
}

} // namespace PcieDriverUtil

LocalBoardProbeResult probeLocalPcieBoards()
{
    LocalBoardProbeResult result;

    {
        auto drv6522 = std::unique_ptr<Wd6522LocalDriver>(new Wd6522LocalDriver());
        QString diag;
        if (drv6522->open(&diag)) {
            result.boards.push_back(std::move(drv6522));
        }
        if (!diag.isEmpty()) result.diagnostics.append(diag);
    }

    {
        auto drv7104 = std::unique_ptr<Wd7104LocalDriver>(new Wd7104LocalDriver());
        QString diag;
        if (drv7104->open(&diag)) {
            result.boards.push_back(std::move(drv7104));
        }
        if (!diag.isEmpty()) result.diagnostics.append(diag);
    }

    return result;
}
