#include "MainWindow.h"
#include "local_pcie_backend.h"
#include "local_v2_recorder.h"
#include "pcie_driver_loader.h"
#include "smb_record_reader.h"
#include "waveformmodel.h"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *expr, int line)
{
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void pumpEvents(int ms)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(5);
    }
}

bool waitUntil(const std::function<bool()> &pred, int timeoutMs = 4000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (pred()) return true;
        QThread::msleep(5);
    }
    return pred();
}

uint32_t popcount32(uint32_t x)
{
    uint32_t c = 0;
    while (x) { x &= (x - 1u); ++c; }
    return c;
}

class MockLocalBoard final : public ILocalBoardDriver
{
public:
    MockLocalBoard(uint16_t id, uint8_t chCount)
        : m_boardId(id), m_chCount(chCount) {}

    uint16_t boardId() const override { return m_boardId; }
    uint8_t cardRange() const override { return m_boardId == FRAME_BOARD_ID_WD7104 ? FRAME_CARD_RANGE_WD7104 : FRAME_CARD_RANGE_6522_10V; }
    QString boardModelName() const override { return m_boardId == FRAME_BOARD_ID_WD7104 ? QStringLiteral("WD7104") : QStringLiteral("WD6522"); }
    QString driverLibraryPath() const override { return QStringLiteral("<mock>"); }

    void fillCaps(board_caps_t &caps) const override
    {
        std::memset(&caps, 0, sizeof(caps));
        caps.board_id = m_boardId;
        caps.card_range = cardRange();
        caps.analog_channels = m_chCount;
        if (m_boardId == FRAME_BOARD_ID_WD7104) {
            caps.cap_flags = FRAME_BOARD_CAP_ACDC_COUPLING | FRAME_BOARD_CAP_GND_COUPLING |
                             FRAME_BOARD_CAP_IMP_50OHM | FRAME_BOARD_CAP_RATE_HZ_CMD |
                             FRAME_BOARD_CAP_PREVIEW_ONLY_HIGH_RATE;
            caps.max_sample_len_k = 65532u;
            static const uint32_t kRates[] = {125000000u, 50000000u, 10000000u, 1000000u, 100000u};
            caps.rate_count = 5u;
            for (int i = 0; i < 5; ++i) caps.rates_hz[i] = kRates[i];
            caps.range_count = 3u;
            caps.ranges[0] = board_range_desc_t{FRAME_RANGE_10V, 0, 0, 10000000u, 12393800u};
            caps.ranges[1] = board_range_desc_t{FRAME_RANGE_5V,  0, 0,  5000000u,  6578900u};
            caps.ranges[2] = board_range_desc_t{FRAME_RANGE_1V,  1, 0,  1000000u,  1237600u};
        } else {
            caps.cap_flags = FRAME_BOARD_CAP_ACDC_COUPLING;
            caps.max_sample_len_k = 4096u;
            static const uint32_t kRates[] = {1000000u, 500000u, 100000u, 10000u};
            caps.rate_count = 4u;
            for (int i = 0; i < 4; ++i) caps.rates_hz[i] = kRates[i];
            caps.range_count = 2u;
            caps.ranges[0] = board_range_desc_t{5u, 0, 0,  5000000u,  6000000u};
            caps.ranges[1] = board_range_desc_t{6u, 0, 0, 10000000u, 12000000u};
        }
    }

    double channelNominalV(uint8_t) const override { return 10.0; }
    double channelScaleVPerLsb(uint32_t, uint8_t) const override { return 12.0 / 32768.0; }
    bool isRateSupported(uint32_t rateHz) const override { return rateHz >= 5000u && rateHz <= 125000000u; }
    int validateFrontend(uint32_t, const uint8_t *, uint32_t, uint32_t, uint32_t) const override { return FRAME_STATUS_OK; }

    int configure(const LocalAcqConfig &cfg, bool) override
    {
        m_cfg = cfg;
        m_cursor = 0;
        m_finiteReady = false;
        return FRAME_STATUS_OK;
    }

    int arm(const LocalAcqConfig &) override
    {
        m_armed = true;
        m_finiteReady = true;
        return FRAME_STATUS_OK;
    }

    int pollFiniteStatus(uint8_t &statusOut) override
    {
        statusOut = m_finiteReady ? 0x03u : 0x00u;
        return FRAME_STATUS_OK;
    }

    int softTrigger() override
    {
        m_finiteReady = true;
        return FRAME_STATUS_OK;
    }

    int readFinitePlanar(const LocalAcqConfig &cfg, std::vector<int16_t> &planarOut, uint32_t &pointsPerChOut) override
    {
        const uint32_t chCount = popcount32(cfg.channelMask);
        const uint32_t count = cfg.sampleLenUnits * FRAME_CAPTURE_UNIT_POINTS;
        planarOut.resize(size_t(chCount) * count);
        for (uint32_t s = 0; s < chCount; ++s) {
            for (uint32_t i = 0; i < count; ++i) {
                planarOut[size_t(s) * count + i] = int16_t((s == 0 ? 12000 : -8000) * std::sin(2.0 * 3.141592653589793 * double(i) / 64.0));
            }
        }
        pointsPerChOut = count;
        return FRAME_STATUS_OK;
    }

    int readContinuousFifoPlanar(const LocalAcqConfig &cfg, uint32_t maxPoints,
                                 std::vector<int16_t> &planarOut, uint32_t &pointsPerChOut,
                                 uint32_t &fifoAvailOut, uint32_t &fifoCapOut) override
    {
        const uint32_t chCount = popcount32(cfg.channelMask);
        const uint32_t chunk = std::min<uint32_t>(maxPoints, 4096u);
        planarOut.resize(size_t(chCount) * chunk);
        for (uint32_t s = 0; s < chCount; ++s) {
            for (uint32_t i = 0; i < chunk; ++i) {
                const uint64_t idx = m_cursor + i;
                if (s == 0) {
                    planarOut[size_t(s) * chunk + i] = int16_t(10000.0 * std::sin(2.0 * 3.141592653589793 * double(idx) / 100.0));
                } else {
                    planarOut[size_t(s) * chunk + i] = int16_t((idx % 2000u) - 1000);
                }
            }
        }
        m_cursor += chunk;
        pointsPerChOut = chunk;
        fifoAvailOut = chunk * 2u;
        fifoCapOut = 4096u * 1024u;
        QThread::msleep(2);
        return FRAME_STATUS_OK;
    }

    void stop() override { m_armed = false; }
    void park() override { m_parked = true; stop(); }
    void close() override { stop(); }

private:
    uint16_t m_boardId;
    uint8_t m_chCount;
    LocalAcqConfig m_cfg{};
    uint64_t m_cursor = 0;
    bool m_armed = false;
    bool m_finiteReady = false;
    bool m_parked = false;
};

void testOfflineFallbackAndLocalUi()
{
    std::printf("--- 1. Offline Fallback & Local Edition UI Isolation ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    WaveformModel *dummyModel = nullptr;
    Q_UNUSED(dummyModel);
    auto *backend = new LocalPcieBackend(nullptr);
    backend->setLocalStorageRoot(tmp.path());
    backend->setCustomBoardProbe([]() {
        LocalBoardProbeResult r;
        r.diagnostics << QStringLiteral("模拟无卡环境");
        return r;
    });

    MainWindow w(nullptr, MainWindow::Edition::LocalPcie, backend);
    CHECK(w.isLocalEdition());
    CHECK(w.deviceBackend() == backend);
    CHECK(w.commManager() == nullptr);
    CHECK(w.restartLowerServiceAction() == nullptr);
    CHECK(w.forceRebootLowerHostAction() == nullptr);
    CHECK(w.windowTitle().contains(QStringLiteral("本机直连版")));

    backend->connectToDevice(QHostAddress::LocalHost, 0);
    pumpEvents(60);
    CHECK(!backend->isConnected());
    CHECK(!backend->hasLocalHardware());
    CHECK(backend->backendStatusText().contains(QStringLiteral("离线")));
}

void testDualBoardProbeAndSwitch()
{
    std::printf("--- 2. Dual-Board Probe (WD7104 4-ch + WD6522 32-ch) & Live Switch ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    WaveformModel model(nullptr, WD6522_CHANNEL_COUNT, true);
    auto *backend = new LocalPcieBackend(&model);
    backend->setLocalStorageRoot(tmp.path());
    backend->setCustomBoardProbe([]() {
        LocalBoardProbeResult r;
        r.boards.push_back(std::unique_ptr<ILocalBoardDriver>(new MockLocalBoard(FRAME_BOARD_ID_WD6522, 32u)));
        r.boards.push_back(std::unique_ptr<ILocalBoardDriver>(new MockLocalBoard(FRAME_BOARD_ID_WD7104, 4u)));
        return r;
    });

    MainWindow w(nullptr, MainWindow::Edition::LocalPcie, backend);
    backend->connectToDevice(QHostAddress::LocalHost, 0);

    CHECK(waitUntil([&]() { return backend->isConnected() && w.hasBoardCaps(); }));
    CHECK(backend->hasLocalHardware());
    CHECK(w.connectedBoardId() == FRAME_BOARD_ID_WD7104);
    CHECK((w.boardCaps().available_boards_mask & FRAME_BOARD_MASK_WD6522) != 0u);
    CHECK((w.boardCaps().available_boards_mask & FRAME_BOARD_MASK_WD7104) != 0u);
    CHECK(w.board6522Button() != nullptr && w.board6522Button()->isEnabled());
    CHECK(w.board7104Button() != nullptr && w.board7104Button()->isEnabled());

    // 切换到低速 32 路
    backend->sendSelectBoard(FRAME_BOARD_ID_WD6522);
    CHECK(waitUntil([&]() { return w.connectedBoardId() == FRAME_BOARD_ID_WD6522; }));
    CHECK(w.boardCaps().analog_channels == 32u);

    // 切回高速 4 路
    backend->sendSelectBoard(FRAME_BOARD_ID_WD7104);
    CHECK(waitUntil([&]() { return w.connectedBoardId() == FRAME_BOARD_ID_WD7104; }));
    CHECK(w.boardCaps().analog_channels == 4u);
}

void testContinuousStreamingAndLocalV2Recording()
{
    std::printf("--- 3. Local Continuous Stream, V2 Recording, SmbRecordReader Roundtrip & Delete ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    WaveformModel model(nullptr, WD6522_CHANNEL_COUNT, true);
    LocalPcieBackend backend(&model);
    backend.setLocalStorageRoot(tmp.path());
    backend.setCustomBoardProbe([]() {
        LocalBoardProbeResult r;
        r.boards.push_back(std::unique_ptr<ILocalBoardDriver>(new MockLocalBoard(FRAME_BOARD_ID_WD7104, 4u)));
        return r;
    });

    backend.connectToDevice(QHostAddress::LocalHost, 0);
    CHECK(backend.isConnected());

    AcquisitionController acq(&backend, &model);
    acq.setDeviceAddress(QStringLiteral("local"));
    acq.setSharePath(tmp.path());

    // 3a. 示波连续流直推 WaveformModel
    ch_cfg_t chCfg{};
    chCfg.enable_mask = 0x3u;
    chCfg.range_code[0] = FRAME_RANGE_10V;
    chCfg.range_code[1] = FRAME_RANGE_10V;
    module_cfg_t modCfg{};
    modCfg.acq_mode = 1u;
    modCfg.clk_mask = FRAME_CLK_100KHZ;
    AcqExtConfig ext{};
    ext.sampleRateHz = 100000u;
    ext.useSampleRateHzCmd = true;
    ext.useBoardFrontendCmd = true;

    acq.start(chCfg, modCfg, 0x3u, AcquisitionController::DataMode::Network,
              100000u, false, FRAME_CARD_RANGE_WD7104, false, false, ext);
    CHECK(waitUntil([&]() {
        const auto *r0 = model.channel(0).ring.get();
        return r0 && r0->totalWritten() >= 8192u;
    }));
    acq.stop();
    pumpEvents(80);

    // 3b. 本地 v2 连续录盘 + SmbRecordReader 逐样点回读校验
    quint64 recId = 0;
    QString recDir;
    QObject::connect(&acq, &AcquisitionController::smbRecordStarted, &acq,
                     [&](quint64 id, const QString &dir) { recId = id; recDir = dir; });

    acq.start(chCfg, modCfg, 0x3u, AcquisitionController::DataMode::Smb,
              100000u, false, FRAME_CARD_RANGE_WD7104, false, false, ext);
    CHECK(waitUntil([&]() { return recId != 0; }));
    pumpEvents(120);
    acq.stop();
    pumpEvents(120);

    const QVector<SmbRecordInfo> recs = listSmbRecords(tmp.path());
    CHECK(recs.size() == 1);
    if (!recs.isEmpty()) {
        CHECK(recs.first().recordId == recId);
        CHECK(recs.first().finalized);
        CHECK(recs.first().channelMask == 0x3u);
        CHECK(recs.first().sampleRate == 100000u);

        const SmbReplayRecording openRec = openSmbReplay(recs.first(), 0);
        CHECK(openRec.error.isEmpty());
        CHECK(openRec.hasEnd);
        CHECK(openRec.totalPoints >= 4096u);
        CHECK(QFileInfo::exists(QDir(recDir).filePath(QStringLiteral("seg-00000000.ovw"))));

        const SmbReplayWindow win = readSmbReplayWindow(openRec, 0u, 200u, 0x3u, 0);
        CHECK(win.warning.isEmpty());
        CHECK(!win.spans.isEmpty());
        if (!win.spans.isEmpty()) {
            const auto &sp = win.spans.first();
            CHECK(sp.bucketPoints == 1u);
            CHECK(sp.channels.size() > 1);
            CHECK(sp.channels[0].size() == 200);
            CHECK(sp.channels[1].size() == 200);
            bool bitExact = true;
            for (int i = 0; i < 200; ++i) {
                const qint16 exp0 = qint16(10000.0 * std::sin(2.0 * 3.141592653589793 * double(i) / 100.0));
                const qint16 exp1 = qint16((i % 2000) - 1000);
                if (sp.channels[0].at(i) != exp0 || sp.channels[1].at(i) != exp1) {
                    bitExact = false;
                    break;
                }
            }
            CHECK(bitExact);
        }
    }

    // 3c. 本地磁盘容量自动回退 (QStorageInfo)
    const SmbStorageInfo sInfo = readSmbStorageInfo(tmp.path());
    CHECK(sInfo.valid);
    CHECK(sInfo.totalBytes > 0u);

    // 3d. 本地记录删除 (CMD_DELETE_DATA)
    bool deleteAck = false;
    uint16_t delSeq = 0;
    QObject::connect(&backend, &ScopeDeviceBackend::commandResponse, &backend,
                     [&](uint8_t cmd, uint16_t seq, const QByteArray &) {
        if (cmd == CMD_DELETE_DATA && seq == delSeq) deleteAck = true;
    });
    delSeq = backend.sendDeleteRecord(recId);
    CHECK(waitUntil([&]() { return deleteAck; }));
    CHECK(!QDir(recDir).exists());
}

void testRepeatTriggerV2Rounds()
{
    std::printf("--- 4. Mode 3 Repeat-Trigger V2 Rounds + SmbRecordReader Parity ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    LocalRecordOpenConfig cfg;
    cfg.rootDir = tmp.path();
    cfg.boardModel = QStringLiteral("WD7104");
    cfg.acqMode = 0u;
    cfg.triggerRun = true;
    cfg.sampleRateHz = 1000000u;
    cfg.channelMask = 0x1u;
    cfg.cardRange = FRAME_CARD_RANGE_WD7104;
    cfg.configuredPointsPerCh = 4096u;
    cfg.hasTrigger = true;
    cfg.trigMode = FRAME_TRIGGER_NORMAL;
    cfg.trigChannel = 0u;
    cfg.trigEdge = FRAME_TRIG_EDGE_RISING;
    cfg.trigLevelUv = 1000000;
    cfg.triggerPoint = 1024u;
    LocalRecordChannelMeta cm;
    cm.ch = 0;
    cm.name = QStringLiteral("CH0");
    cm.rangeCode = FRAME_RANGE_10V;
    cm.rangeV = 10.0;
    cm.scaleVPerLsb = 12.3938 / 32768.0;
    cfg.channels.push_back(cm);

    LocalV2Recorder rec;
    QString err;
    CHECK(rec.open(cfg, &err));

    std::vector<int16_t> samples(4096u);
    for (uint32_t r = 1; r <= 3; ++r) {
        for (uint32_t i = 0; i < 4096u; ++i) samples[i] = int16_t(r * 1000 + int(i % 256u));
        uint32_t outRound = 0;
        CHECK(rec.writeTriggerRound(samples.data(), 4096u, FRAME_TRIGGER_EVENT_EDGE,
                                    1796050837000000000LL + int64_t(r) * 100000000LL,
                                    int64_t(r) * 100000000LL, &outRound, &err));
        CHECK(outRound == r);
    }
    CHECK(rec.finish(FRAME_STATUS_OK));

    const QVector<SmbRecordInfo> recs = listSmbRecords(tmp.path());
    CHECK(recs.size() == 1);
    if (!recs.isEmpty()) {
        CHECK(recs.first().triggerRun);
        CHECK(recs.first().completedRounds == 3u);
        const SmbReplayRecording r2 = openSmbReplay(recs.first(), 2u);
        CHECK(r2.error.isEmpty());
        CHECK(r2.totalPoints == 4096u);
        const SmbReplayWindow win = readSmbReplayWindow(r2, 0u, 16u, 0x1u, 0);
        CHECK(win.warning.isEmpty());
        CHECK(!win.spans.isEmpty());
        if (!win.spans.isEmpty()) {
            const auto &sp = win.spans.first();
            CHECK(sp.channels[0].size() == 16);
            CHECK(sp.channels[0].at(0) == 2000);
            CHECK(sp.channels[0].at(15) == 2015);
        }
    }
}

void testWd7104EpcsCalibrationAndLegacyNegTrg()
{
    std::printf("--- 5. WD7104 EPCS Calibration, Neg-Trigger Compensation & Driver Path Resolution ---\n");
    using namespace PcieDriverUtil;

    // 5a. 采样率基频索引归一化（0->125M, 1..8->100M）
    CHECK(wd7104ClockBaseIndex(0u) == 0u);
    for (uint16_t clk = 1u; clk <= 8u; ++clk) {
        CHECK(wd7104ClockBaseIndex(clk) == 1u);
    }

    // 5b. EPCS 扇区 4 三格式自动解码：空白 / 旧版一维 ×200 & ×1000 / 新版二维 36 项
    double rg[kWd7104RangeCount][kWd7104ChannelCount]{};
    uint16_t words[36]{};
    std::memset(words, 0xFF, sizeof(words));
    wd7104DecodeRangGainSector(words, rg);
    CHECK(std::fabs(rg[0][0] - 10.0) < 1e-9);
    CHECK(std::fabs(rg[3][3] - 10.0) < 1e-9);
    CHECK(std::fabs(rg[4][0] - 1.0) < 1e-9);
    CHECK(std::fabs(rg[8][3] - 1.0) < 1e-9);

    // 旧版一维 9 项 ×200（pData[0..3]=2000, pData[4..8]=2000 模拟全 10 迁移板卡）
    std::memset(words, 0x00, sizeof(words));
    for (int r = 0; r < 9; ++r) words[r] = 2000u;
    wd7104DecodeRangGainSector(words, rg);
    CHECK(std::fabs(rg[0][2] - 10.0) < 1e-9);
    CHECK(std::fabs(rg[7][3] - 10.0) < 1e-9);

    // 旧版一维 9 项 ×1000（pData[0]=10000 -> scale=1000.0）
    std::memset(words, 0xFF, sizeof(words));
    for (int r = 0; r < 4; ++r) words[r] = 10000u;
    for (int r = 4; r < 9; ++r) words[r] = 1000u;
    wd7104DecodeRangGainSector(words, rg);
    CHECK(std::fabs(rg[1][1] - 10.0) < 1e-9);
    CHECK(std::fabs(rg[6][2] - 1.0) < 1e-9);

    // 新版二维 36 项逐通道解码 + 异常值兜底
    for (int r = 0; r < 9; ++r) {
        for (int ch = 0; ch < 4; ++ch) {
            const double val = (r < 4 ? 10.0 : 1.0) + 0.05 * double(ch);
            words[r * 4 + ch] = uint16_t(std::lrint(val * 200.0));
        }
    }
    words[5 * 4 + 2] = 0u;      // 0 应回退标称 1.0
    words[2 * 4 + 1] = 20000u;  // 100.0 超出 [0.05, 50.0] 应回退标称 10.0
    wd7104DecodeRangGainSector(words, rg);
    CHECK(std::fabs(rg[0][3] - 10.15) < 1e-9);
    CHECK(std::fabs(rg[4][1] - 1.05) < 1e-9);
    CHECK(std::fabs(rg[5][2] - 1.0) < 1e-9);
    CHECK(std::fabs(rg[2][1] - 10.0) < 1e-9);

    // 5c. 校准电压 <-> Raw16 互转（含正负增益不对称、Zero_SYS 与饱和限幅）
    const double fullV = 12.3938;
    const double gPos = 1.025;
    const double gNeg = 0.975;
    const double zSys = 0.015;
    const int16_t posCode = wd7104VoltsToRaw16(5.0, fullV, gPos, gNeg, zSys);
    const double posBack = wd7104Raw16ToVolts(posCode, fullV, gPos, gNeg, zSys);
    CHECK(std::fabs(posBack - 5.0) < 1e-3);

    const int16_t negCode = wd7104VoltsToRaw16(-4.2, fullV, gPos, gNeg, zSys);
    const double negBack = wd7104Raw16ToVolts(negCode, fullV, gPos, gNeg, zSys);
    CHECK(std::fabs(negBack - (-4.2)) < 1e-3);
    CHECK(wd7104VoltsToRaw16(50.0, fullV, gPos, gNeg, zSys) == 32767);
    CHECK(wd7104VoltsToRaw16(-50.0, fullV, gPos, gNeg, zSys) == -32768);
    CHECK(wd7104VoltsToRaw16(1.0, fullV, 0.0, 0.0, 0.0) != 0); // 防除零

    // 5d. 旧版负触发电平寄存器补偿（TRGLVL_ADDR = 0x0044）
    uint32_t regVal = 0u;
    CHECK(!wd7104ComputeLegacyNegTrgReg(FRAME_TRIG_EDGE_RISING, +2.0, fullV, 1.0, 1.0, 0.0, regVal));
    CHECK(wd7104ComputeLegacyNegTrgReg(FRAME_TRIG_EDGE_FALLING, -3.0, fullV, 1.0, 1.0, 0.0, regVal));
    CHECK((regVal >> 16) == FRAME_TRIG_EDGE_FALLING);
    const int16_t negTrgCode = int16_t(uint16_t(regVal & 0xFFFFu));
    const int16_t expNegCode = int16_t(std::lrint((-3.0 * 32767.0) / fullV));
    CHECK(std::abs(int(negTrgCode) - int(expNegCode)) <= 1);

    // 正触发电平被负 Zero 拉为负时同样触发补偿，超满量程负电平钳位至 -32768 (0x8000)
    CHECK(wd7104ComputeLegacyNegTrgReg(FRAME_TRIG_EDGE_RISING, +0.2, 1.2376, 1.0, 1.0, -0.5, regVal));
    CHECK(int16_t(uint16_t(regVal & 0xFFFFu)) < 0);
    CHECK(wd7104ComputeLegacyNegTrgReg(FRAME_TRIG_EDGE_RISING, -20.0, 1.2376, 1.0, 1.0, 0.0, regVal));
    CHECK(uint16_t(regVal & 0xFFFFu) == 0x8000u);

    // 5e. WD6522 Linux 零拷贝直读结构体 ABI 与可选符号判定
    CHECK(sizeof(Daq2RawStream) == 40u);
    CHECK(sizeof(Daq2RawBlock) == 24u);
    Wd6522ZeroCopySymbols syms;
    CHECK(!syms.hasStreamPath() && !syms.hasCapturePath());
    int dummy = 0;
    syms.initRawStream = &dummy;
    CHECK(!syms.hasStreamPath());
    syms.readStreamRaw16 = &dummy;
    CHECK(syms.hasStreamPath());
    syms.readCaptureRaw16 = &dummy;
    CHECK(syms.hasCapturePath());

    // 5f. Windows / Linux 候选驱动搜索路径与缺失驱动容错
    const QStringList winPaths = candidateDriverLibraryPaths(
        QStringLiteral("C:/custom/WDOSC.dll"), QStringLiteral("WDOSC"),
        QStringLiteral("libWDOSC.so"), QStringLiteral("D:/app"), true);
    CHECK(winPaths.size() == 4);
    CHECK(winPaths.at(0) == QStringLiteral("C:/custom/WDOSC.dll"));
    CHECK(winPaths.at(1).endsWith(QStringLiteral("/WDOSC.dll")));
    CHECK(winPaths.at(2).endsWith(QStringLiteral("/drivers/WDOSC.dll")));
    CHECK(winPaths.at(3) == QStringLiteral("WDOSC"));

    const QStringList linuxPaths = candidateDriverLibraryPaths(
        QString(), QStringLiteral("WDDAQ2"), QStringLiteral("libWDDAQ2.so"),
        QStringLiteral("/opt/scope/bin"), false);
    CHECK(linuxPaths.size() == 5);
    CHECK(linuxPaths.at(0) == QStringLiteral("/opt/scope/bin/libWDDAQ2.so"));
    CHECK(linuxPaths.at(1) == QStringLiteral("/opt/scope/bin/drivers/libWDDAQ2.so"));
    CHECK(linuxPaths.at(2) == QStringLiteral("/opt/scope/bin/../lib/libWDDAQ2.so"));
    CHECK(linuxPaths.at(3) == QStringLiteral("/usr/local/lib/libWDDAQ2.so"));
    CHECK(linuxPaths.at(4) == QStringLiteral("libWDDAQ2.so"));

    // 指向不存在路径时 probeLocalPcieBoards 必须安全降级返回空板卡与诊断信息
    qputenv("WD7104_LIB_PATH", QByteArray("/nonexistent_dir_for_test/missing_wdosc.dll"));
    qputenv("WD6522_LIB_PATH", QByteArray("/nonexistent_dir_for_test/missing_wddaq2.dll"));
    const LocalBoardProbeResult probeRes = probeLocalPcieBoards();
    qunsetenv("WD7104_LIB_PATH");
    qunsetenv("WD6522_LIB_PATH");
    CHECK(probeRes.boards.empty());
    CHECK(probeRes.diagnostics.size() == 2);
}

void testUnifiedDualModeSwitchAndDragDropOpen()
{
    std::printf("--- 6. Unified Dual-Mode Backend Switch (Network <-> Local PCIe) & Drag/CLI File Open ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    QSettings().setValue(QStringLiteral("device/accessMode"), QStringLiteral("network"));
    MainWindow w(nullptr, MainWindow::Edition::Network, nullptr);
    CHECK(w.supportsAccessModeSwitch());
    CHECK(!w.isLocalEdition());
    CHECK(w.commManager() != nullptr);
    CHECK(w.acceptDrops());

    // 运行时无缝切换至本机 PCIe 直连模式
    CHECK(w.switchDeviceAccessMode(true));
    CHECK(w.isLocalEdition());
    CHECK(w.commManager() == nullptr);
    CHECK(w.windowTitle().contains(QStringLiteral("本机直连")));

    // 再切回远程下位机 (TCP/IP) 模式
    CHECK(w.switchDeviceAccessMode(false));
    CHECK(!w.isLocalEdition());
    CHECK(w.commManager() != nullptr);
    CHECK(w.windowTitle() == QStringLiteral("加固型分布式存储示波器"));

    // 验证拖拽 / CLI 路径打开 .tdms 与 .json 预设
    auto *liveModel = w.model();
    CHECK(liveModel != nullptr);
    if (liveModel) {
        auto &c0 = liveModel->channelWritable(0);
        c0.enabled = c0.visible = true;
        c0.sampleRate = 1000000.0;
        c0.rangeVpp = 5.0;
        c0.probe = 1.0;
        c0.cardRange = 0;
        c0.samples.resize(256);
        for (int i = 0; i < 256; ++i) c0.samples[i] = qint16((i * 123) % 8000 - 4000);
        c0.offlineData = true;

        const QString tdmsPath = QDir(tmp.path()).filePath(QStringLiteral("drop_test.tdms"));
        const QString jsonPath = QDir(tmp.path()).filePath(QStringLiteral("drop_preset.json"));
        QString err;
        CHECK(w.exportTdmsToFile(tdmsPath, &err));
        CHECK(w.savePresetToFile(jsonPath, &err));
        CHECK(w.openDroppedOrCliPath(tdmsPath, &err));
        CHECK(w.openDroppedOrCliPath(jsonPath, &err));
    }
}

void testDualScreenFloatingWorkspaceLayout()
{
    std::printf("--- 7. Dual-Screen Floating Workspace Layout & Dock-All Recovery ---\n");
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    auto *backend = new LocalPcieBackend(nullptr);
    backend->setLocalStorageRoot(tmp.path());
    backend->setCustomBoardProbe([]() { return LocalBoardProbeResult{}; });

    MainWindow w(nullptr, MainWindow::Edition::LocalPcie, backend);
    w.applyWorkspacePreset(MainWindow::WorkspacePreset::DualScreenFloat);

    CHECK(w.protocolDock() != nullptr && w.protocolDock()->isFloating() && !w.protocolDock()->isHidden());
    CHECK(w.fftDock() != nullptr && w.fftDock()->isFloating() && !w.fftDock()->isHidden());
    CHECK(w.measureDock() != nullptr && w.measureDock()->isFloating() && !w.measureDock()->isHidden());
    CHECK(w.model() != nullptr && w.model()->fftConfig().enabled);
    CHECK(w.replayModel() != nullptr && w.replayModel()->fftConfig().enabled);
    CHECK(w.isTopParamsCollapsed());

    // 确认菜单栏中存在「双屏独立悬浮布局」与「全部停靠回主窗」入口
    auto hasMenuAction = [](QMenu *menu, const QString &text) {
        if (!menu) return false;
        for (QAction *act : menu->actions()) {
            if (act && act->text() == text) return true;
        }
        return false;
    };
    CHECK(hasMenuAction(w.layoutMenu(), QStringLiteral("双屏独立悬浮布局")));
    CHECK(hasMenuAction(w.layoutMenu(), QStringLiteral("全部停靠回主窗")));
    CHECK(hasMenuAction(w.viewMenu(), QStringLiteral("双屏独立悬浮布局")));
    CHECK(hasMenuAction(w.viewMenu(), QStringLiteral("全部停靠回主窗")));

    w.dockAllFloatingWindows();
    CHECK(!w.protocolDock()->isFloating());
    CHECK(!w.fftDock()->isFloating());
    CHECK(!w.measureDock()->isFloating());
    CHECK(!w.generalDock()->isFloating());
    CHECK(!w.channelsDock()->isFloating());
    CHECK(!w.acqDisplayDock()->isFloating());
    CHECK(!w.mathDock()->isFloating());
    CHECK(!w.cursorDock()->isFloating());
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);
    QTemporaryDir settingsDir;
    app.setOrganizationName(QStringLiteral("WDTests"));
    app.setApplicationName(QStringLiteral("LocalPcieBackendTest"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());

    testOfflineFallbackAndLocalUi();
    testDualBoardProbeAndSwitch();
    testContinuousStreamingAndLocalV2Recording();
    testRepeatTriggerV2Rounds();
    testWd7104EpcsCalibrationAndLegacyNegTrg();
    testUnifiedDualModeSwitchAndDragDropOpen();
    testDualScreenFloatingWorkspaceLayout();

    std::printf("\n========================================\n");
    std::printf("Local PCIe Backend Tests: %d PASSED, %d FAILED\n", g_pass, g_fail);
    std::printf("========================================\n");
    return g_fail == 0 ? 0 : 1;
}
