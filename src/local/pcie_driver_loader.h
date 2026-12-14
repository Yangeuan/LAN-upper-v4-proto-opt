#ifndef PCIE_DRIVER_LOADER_H
#define PCIE_DRIVER_LOADER_H

#include "frame_def.h"

#include <QString>
#include <QStringList>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

struct LocalAcqConfig {
    uint32_t channelMask = 0x1u;
    std::array<uint8_t, WD6522_CHANNEL_COUNT> rangeCode{};
    uint32_t acMask = 0u;
    uint32_t gndMask = 0u;
    uint32_t imp50OhmMask = 0u;
    uint32_t sampleRateHz = 100000u;
    uint8_t acqMode = 1u;          // 0 = 定长触发, 1 = 连续流
    uint32_t sampleLenUnits = 4u;  // 单位 = FRAME_CAPTURE_UNIT_POINTS (1024)
    int32_t postTrgUnits = 0;      // 单位 = 1024
    uint8_t trgMode = 0u;          // 0 = 软触发, 3 = 内触发, 5/9 = 外触发
    uint8_t trgCh = 0u;
    uint8_t trgEdge = 0u;
    int32_t trgLevelUv = 0;
    uint16_t pulseBot01Us = 10u;
    uint16_t pulseTop01Us = 1000u;
};

/**
 * @brief 本地 PCIe 采集卡统一抽象接口（屏蔽 Windows .dll / Linux .so 及 4路/32路 硬件差异）。
 */
class ILocalBoardDriver
{
public:
    virtual ~ILocalBoardDriver() = default;

    virtual uint16_t boardId() const = 0;
    virtual uint8_t cardRange() const = 0;
    virtual QString boardModelName() const = 0;
    virtual QString driverLibraryPath() const = 0;
    virtual void fillCaps(board_caps_t &caps) const = 0;
    virtual double channelNominalV(uint8_t rangeCode) const = 0;
    virtual double channelScaleVPerLsb(uint32_t ch, uint8_t rangeCode) const = 0;
    virtual bool isRateSupported(uint32_t rateHz) const = 0;
    virtual int validateFrontend(uint32_t chMask, const uint8_t *ranges,
                                 uint32_t acMask, uint32_t gndMask, uint32_t imp50OhmMask) const = 0;

    virtual int configure(const LocalAcqConfig &cfg, bool force) = 0;
    virtual int arm(const LocalAcqConfig &cfg) = 0;
    virtual int pollFiniteStatus(uint8_t &statusOut) = 0;
    virtual int softTrigger() = 0;
    virtual int readFinitePlanar(const LocalAcqConfig &cfg, std::vector<int16_t> &planarOut,
                                 uint32_t &pointsPerChOut) = 0;
    virtual int readContinuousFifoPlanar(const LocalAcqConfig &cfg, uint32_t maxPoints,
                                         std::vector<int16_t> &planarOut, uint32_t &pointsPerChOut,
                                         uint32_t &fifoAvailOut, uint32_t &fifoCapOut) = 0;
    virtual void stop() = 0;
    virtual void park() = 0;
    virtual void close() = 0;
};

struct LocalBoardProbeResult {
    std::vector<std::unique_ptr<ILocalBoardDriver>> boards;
    QStringList diagnostics;
};

/**
 * @brief WD7104 EPCS 校准表与驱动底层辅助工具（供本地驱动与自动化单测复用）。
 */
namespace PcieDriverUtil {

constexpr uint32_t kWd7104RangeCount = 9u;
constexpr uint32_t kWd7104ChannelCount = 4u;
constexpr uint32_t kWd7104RegTrgLvl = 0x0044u;

struct Wd7104CalTable {
    uint8_t valid[2][kWd7104RangeCount][2]{};
    double zero[2][kWd7104RangeCount][2][kWd7104ChannelCount]{};
    double gainPos[2][kWd7104RangeCount][2][kWd7104ChannelCount]{};
    double gainNeg[2][kWd7104RangeCount][2][kWd7104ChannelCount]{};
    double zeroSys[kWd7104ChannelCount]{};
    double rangGain[kWd7104RangeCount][kWd7104ChannelCount]{};
    bool zeroSysValid = false;
    bool rangGainValid = false;

    Wd7104CalTable();
};

// 对齐 Linux sdk_src/WDDAQ2.h 中 DAQ2_RAW_STREAM / DAQ2_RAW_BLOCK 零拷贝直读结构体
struct Daq2RawStream {
    uint64_t read_point = 0;
    uint64_t written_points = 0;
    uint64_t observed_ns = 0;
    uint32_t write_offset = 0;
    uint32_t sample_rate = 0;
    uint32_t channel_mask = 0;
};

struct Daq2RawBlock {
    uint64_t first_point = 0;
    uint64_t total_points = 0;
    uint32_t points_per_channel = 0;
};

// WD7104 采样率基频索引归一化：0 -> 125MHz (0)，1..8 -> 100MHz (1)
uint16_t wd7104ClockBaseIndex(uint16_t sampleClk);

// WD7104 标称 RangGain：r=0..3 -> 10.0，r=4..8 -> 1.0
double wd7104DefaultRangGain(uint16_t rangeIdx);

// 解析 EPCS 扇区 4（自动兼容空白扇区、旧版一维 9 项 ×200/×1000 与新版二维 36 项）
void wd7104DecodeRangGainSector(const uint16_t rawWords[36],
                                double out[kWd7104RangeCount][kWd7104ChannelCount]);

// WD7104 硬件 DAC 消零后的精确电压/ADC 原始码互转
double wd7104Raw16ToVolts(int16_t rawCode, double fullScaleV,
                          double gainPos, double gainNeg, double zeroSysV);
int16_t wd7104VoltsToRaw16(double volts, double fullScaleV,
                           double gainPos, double gainNeg, double zeroSysV);

// 旧版 WD7104 API 负触发电平寄存器补偿（TRGLVL_ADDR = 0x0044）
// 若需重写寄存器返回 true 并填充 regValOut；否则返回 false。
bool wd7104ComputeLegacyNegTrgReg(uint16_t trgEdge, double levelV, double fullScaleV,
                                  double gainPos, double gainNeg, double zeroV,
                                  uint32_t &regValOut);

// 跨平台驱动库查找候选路径（支持测试分别校验 Windows / Linux 查找顺序）
QStringList candidateDriverLibraryPaths(const QString &envOverride,
                                        const QString &winBaseName,
                                        const QString &linuxLibName,
                                        const QString &appDir,
                                        bool isWindows);

// WD6522 Linux 零拷贝直读可选符号完整度判定
struct Wd6522ZeroCopySymbols {
    void *initRawStream = nullptr;
    void *readStreamRaw16 = nullptr;
    void *readCaptureRaw16 = nullptr;

    bool hasStreamPath() const { return initRawStream != nullptr && readStreamRaw16 != nullptr; }
    bool hasCapturePath() const { return readCaptureRaw16 != nullptr; }
};

} // namespace PcieDriverUtil

/**
 * @brief 自动探测本机已安装的所有 PCIe 采集卡（同时支持高速 4 路与低速 32 路，跨 Windows / Linux）。
 */
LocalBoardProbeResult probeLocalPcieBoards();

#endif // PCIE_DRIVER_LOADER_H
